// SPDX-License-Identifier: GPL-2.0-only
/*
 * Shared memory / LK tag parsing for the T800 CCCI port.
 *
 * The layout mirrors vendor ccci_util_lib_fo.c for generation 6293:
 *  - chosen/ccci,modem_info_v2 points at the LK tag buffer,
 *  - smem_layout/base and ccb_info describe the two bank4 windows,
 *  - the per-region map is the md1_6293_{non,cacheable} table.
 */
#include <linux/device.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <asm/pgtable.h>

#include "t800_ccci.h"

#define T800_LK_INFO_MAX_SIZE	0x10000
#define T800_LK_TAG_V1_SIZE	28
#define T800_LK_TAG_V2_SIZE	76
#define T800_CCCI_BANK4_NC_BASE	0x40000000ULL

struct t800_lk_info_v2 {
	__le64 lk_info_base_addr;
	__le32 lk_info_size;
	__le32 lk_info_err_no;
	__le32 lk_info_version;
	__le32 lk_info_tag_num;
	__le32 lk_info_ld_flag;
	__le32 lk_info_ld_md_errno[4];
} __packed;

struct t800_smem_layout_tag {
	__le64 base_addr;
	__le32 ap_md1_smem_offset;
	__le32 ap_md1_smem_size;
	__le32 ap_md3_smem_offset;
	__le32 ap_md3_smem_size;
	__le32 md1_md3_smem_offset;
	__le32 md1_md3_smem_size;
	__le32 total_smem_size;
} __packed;

struct t800_ccb_info_tag {
	__le64 ccb_data_buffer_addr;
	__le32 ccb_data_buffer_size;
} __packed;

struct t800_modem_info_tag {
	__le64 base_addr;
	__le32 size;
	u8 md_id;
	u8 errno;
	u8 md_type;
	u8 ver;
	__le32 reserved[2];
} __packed;

/* Region descriptors for MT6771 generation 6293 (see ccci_modem.c). */
struct t800_region_desc {
	u32 id;
	u32 offset;
	u32 size;
	u32 flags;
};

static const struct t800_region_desc t800_nc_desc[] = {
	{ T800_SMEM_RAW_MDCCCI_DBG,	0,		2 * 1024,	0 },
	{ T800_SMEM_RAW_MDSS_DBG,	2 * 1024,	10 * 1024,	0 },
	{ T800_SMEM_RAW_RESERVED,	12 * 1024,	46 * 1024,	0 },
	{ T800_SMEM_RAW_RUNTIME_DATA,	58 * 1024,	4 * 1024,	0 },
	{ T800_SMEM_RAW_FORCE_ASSERT,	62 * 1024,	1 * 1024,	0 },
	{ T800_SMEM_RAW_DBM,		T800_CCCI_DBM_OFFSET,
					T800_CCCI_DBM_TOTAL,	0 },
	{ T800_SMEM_CCISM_SCP,		64 * 1024,	32 * 1024,	0 },
	{ T800_SMEM_RAW_CCB_CTRL,	96 * 1024,	4 * 1024,
					T800_SMF_NCLR_FIRST },
	{ T800_SMEM_RAW_NETD,		100 * 1024,	4 * 1024,	0 },
	{ T800_SMEM_RAW_USB,		104 * 1024,	4 * 1024,	0 },
	{ T800_SMEM_RAW_AUDIO,		108 * 1024,	52 * 1024,
					T800_SMF_NCLR_FIRST },
	{ T800_SMEM_CCISM_MCU,		160 * 1024,	(720 + 1) * 1024, 0 },
	{ T800_SMEM_CCISM_MCU_EXP,	881 * 1024,	(120 + 1) * 1024, 0 },
	{ T800_SMEM_RAW_DFD,		1024 * 1024,	0,		0 },
	{ T800_SMEM_RAW_UDC_DATA,	1024 * 1024,	0,		0 },
	{ T800_SMEM_RAW_AMMS_POS,	1024 * 1024,	0,
					T800_SMF_NCLR_FIRST },
	{ T800_SMEM_RAW_ALIGN_PADDING,	1024 * 1024,	0,
					T800_SMF_NCLR_FIRST },
	{ T800_SMEM_RAW_LWA,		1024 * 1024,	0,		0 },
	{ T800_SMEM_RAW_PHY_CAP,	1024 * 1024,	0,
					T800_SMF_NCLR_FIRST },
};

static const struct t800_region_desc t800_cache_desc[] = {
	{ T800_SMEM_CCB_DHL,		0,		2 * 1024 * 1024, 0 },
	{ T800_SMEM_CCB_MD_MONITOR,	0,		2 * 1024 * 1024, 0 },
	{ T800_SMEM_CCB_META,		0,		2 * 1024 * 1024, 0 },
	{ T800_SMEM_RAW_DHL,		2 * 1024 * 1024, 20 * 1024 * 1024, 0 },
	{ T800_SMEM_RAW_MDM,		2 * 1024 * 1024, 20 * 1024 * 1024, 0 },
	{ T800_SMEM_RAW_UDC_DESCTAB,	0,		0,		0 },
	{ T800_SMEM_RAW_MD_CONSYS,	0,		0,
					T800_SMF_NCLR_FIRST },
	{ T800_SMEM_RAW_USIP,		0,		0,
					T800_SMF_NCLR_FIRST },
};

/*
 * Map reserved System RAM with write-combine attributes.  The memory is
 * still present in the linear map (LK reserved-memory nodes do not carry
 * no-map), so ioremap_wc() would refuse it; build the same kind of WC
 * alias the vendor ccci_map_phy_addr() uses via vmap.
 */
static void __iomem *t800_map_wc(phys_addr_t phys, size_t size)
{
	unsigned int nr_pages, i;
	struct page **pages;
	void *vaddr;

	if (!size)
		return NULL;
	phys &= PAGE_MASK;
	size = PAGE_ALIGN(size);
	nr_pages = size >> PAGE_SHIFT;
	if (!nr_pages)
		return NULL;

	if (!pfn_valid(PHYS_PFN(phys)))
		return ioremap_wc(phys, size);

	pages = kcalloc(nr_pages, sizeof(*pages), GFP_KERNEL);
	if (!pages)
		return NULL;
	for (i = 0; i < nr_pages; i++) {
		unsigned long pfn = PHYS_PFN(phys) + i;

		if (!pfn_valid(pfn)) {
			kfree(pages);
			return NULL;
		}
		pages[i] = pfn_to_page(pfn);
	}
	vaddr = vmap(pages, nr_pages, VM_MAP,
		     pgprot_writecombine(PAGE_KERNEL));
	kfree(pages);
	return (void __iomem *)vaddr;
}

static void t800_unmap_wc(void __iomem *addr)
{
	if (!addr)
		return;
	if (is_vmalloc_addr((void *)addr))
		vunmap((void *)addr);
	else
		iounmap(addr);
}

static int t800_find_tag(struct t800_ccci *c, const char *name, void *out,
			 size_t size, bool *found)
{
	struct t800_lk_info_v2 info;
	struct device_node *chosen;
	const void *prop;
	int prop_len;
	u32 tag_num, version, tag_size;
	u32 off = 0, i;
	bool v2;

	*found = false;
	chosen = of_find_node_by_path("/chosen");
	if (!chosen)
		return -ENODEV;
	prop = of_get_property(chosen, "ccci,modem_info_v2", &prop_len);
	of_node_put(chosen);
	if (!prop || prop_len < (int)sizeof(info))
		return -ENODEV;
	memcpy(&info, prop, sizeof(info));
	version = le32_to_cpu(info.lk_info_version);
	tag_num = le32_to_cpu(info.lk_info_tag_num);
	if (!c->mem.tag_vir)
		return -ENODEV;
	if (tag_num > 128)
		tag_num = 128;
	v2 = version >= 2;
	tag_size = v2 ? T800_LK_TAG_V2_SIZE : T800_LK_TAG_V1_SIZE;
	for (i = 0; i < tag_num; i++) {
		u8 hdr[T800_LK_TAG_V2_SIZE] = { };
		char tname[65];
		__le32 vals[3];
		u32 data_off, data_size, next_off;

		if (off + tag_size > c->mem.tag_size)
			break;
		memcpy_fromio(hdr, c->mem.tag_vir + off, tag_size);
		if (v2) {
			memcpy(tname, hdr, 64);
			tname[64] = '\0';
			memcpy(vals, hdr + 64, sizeof(vals));
		} else {
			memcpy(tname, hdr, 16);
			tname[16] = '\0';
			memcpy(vals, hdr + 16, sizeof(vals));
		}
		data_off = le32_to_cpu(vals[0]);
		data_size = le32_to_cpu(vals[1]);
		next_off = le32_to_cpu(vals[2]);
		if (!strcmp(tname, name)) {
			u32 copy = data_size < size ? data_size : size;

			if (copy) {
				if (data_off + copy > c->mem.tag_size)
					return -EINVAL;
				memcpy_fromio(out, c->mem.tag_vir + data_off,
					      copy);
			}
			*found = true;
			return copy;
		}
		if (!next_off || next_off <= off ||
		    next_off >= c->mem.tag_size)
			break;
		off = next_off;
	}
	return 0;
}

static struct t800_region *find_region(struct t800_region *regs, int nr,
				       u32 id)
{
	int i;

	for (i = 0; i < nr; i++) {
		if (regs[i].id == id)
			return &regs[i];
	}
	return NULL;
}

void __iomem *t800_ccci_smem(struct t800_ccci *c, u32 id, u32 *size)
{
	struct t800_region *r;

	r = find_region(c->mem.nc, c->mem.nr_nc, id);
	if (!r)
		r = find_region(c->mem.cache, c->mem.nr_cache, id);
	if (!r) {
		if (size)
			*size = 0;
		return NULL;
	}
	if (size)
		*size = r->size;
	return r->ap_vir;
}

struct t800_region *t800_ccci_smem_region(struct t800_ccci *c, u32 id)
{
	struct t800_region *r;

	r = find_region(c->mem.nc, c->mem.nr_nc, id);
	if (!r)
		r = find_region(c->mem.cache, c->mem.nr_cache, id);
	return r;
}

u64 t800_ccci_smem_md_phy(struct t800_ccci *c, u32 id, u32 *size)
{
	struct t800_region *r;

	r = find_region(c->mem.nc, c->mem.nr_nc, id);
	if (!r)
		r = find_region(c->mem.cache, c->mem.nr_cache, id);
	if (!r) {
		if (size)
			*size = 0;
		return 0;
	}
	if (size)
		*size = r->size;
	return r->md_phy;
}

int t800_ccci_mem_init(struct t800_ccci *c)
{
	struct t800_ccci_mem *m = &c->mem;
	struct device_node *chosen;
	const void *prop;
	int prop_len;
	struct t800_lk_info_v2 info;
	struct t800_smem_layout_tag layout;
	struct t800_ccb_info_tag ccb;
	struct t800_modem_info_tag mdinf;
	u32 cache_off = 0x8000000;
	u32 phy_cap = 0;
	u32 hdr_count = 0;
	u32 raw_img_size = 0;
	u64 nc_phys, nc_size, c_phys, c_size;
	u64 nc_round, c_round;
	bool found;
	int i;

	memset(m, 0, sizeof(*m));
	chosen = of_find_node_by_path("/chosen");
	if (!chosen)
		return -ENODEV;
	prop = of_get_property(chosen, "ccci,modem_info_v2", &prop_len);
	of_node_put(chosen);
	if (!prop || prop_len < (int)sizeof(info)) {
		dev_err(c->dev, "chosen/ccci,modem_info_v2 missing (%d)\n",
			prop_len);
		return -ENODEV;
	}
	memcpy(&info, prop, sizeof(info));
	if (le64_to_cpu(info.lk_info_base_addr) == 0) {
		dev_err(c->dev, "LK modem info has no tag buffer\n");
		return -ENODEV;
	}
	m->tag_size = T800_LK_INFO_MAX_SIZE;
	m->tag_vir = t800_map_wc(le64_to_cpu(info.lk_info_base_addr),
				 m->tag_size);
	if (!m->tag_vir) {
		dev_err(c->dev, "cannot map LK tag buffer 0x%llx\n",
			le64_to_cpu(info.lk_info_base_addr));
		return -ENOMEM;
	}

	if (t800_find_tag(c, "smem_layout", &layout, sizeof(layout),
			  &found) != sizeof(layout) || !found) {
		dev_err(c->dev, "smem_layout tag missing\n");
		goto err_tags;
	}
	if (t800_find_tag(c, "ccb_info", &ccb, sizeof(ccb), &found) !=
	    sizeof(ccb) || !found) {
		dev_err(c->dev, "ccb_info tag missing\n");
		goto err_tags;
	}
	if (t800_find_tag(c, "md1_smem_cahce_offset", &cache_off,
			  sizeof(cache_off), &found) == sizeof(cache_off) &&
	    found)
		dev_info(c->dev, "smem cache offset 0x%x\n", cache_off);
	if (t800_find_tag(c, "md1_phy_cap", &phy_cap, sizeof(phy_cap),
			  &found) != sizeof(phy_cap) || !found)
		phy_cap = 0;
	m->phy_cap_size = phy_cap;
	if (t800_find_tag(c, "hdr_count", &hdr_count, sizeof(hdr_count),
			  &found) == sizeof(hdr_count) && found && hdr_count) {
		if (t800_find_tag(c, "hdr_tbl_inf", &mdinf, sizeof(mdinf),
				  &found) == sizeof(mdinf) && found) {
			m->md_img_base = le64_to_cpu(mdinf.base_addr);
			m->md_img_size = le32_to_cpu(mdinf.size);
		}
	}
	/* The MD_IMAGE_START_MEMORY runtime feature reports the raw md1img
	 * size (tag md1img), matching vendor ccci_image_info.size. */
	if (t800_find_tag(c, "md1img", &raw_img_size, sizeof(raw_img_size),
			  &found) == sizeof(raw_img_size) && found)
		m->md_img_size = raw_img_size;
	m->smem_cache_offset = cache_off;

	nc_phys = le64_to_cpu(layout.base_addr) +
		  le32_to_cpu(layout.ap_md1_smem_offset);
	nc_size = le32_to_cpu(layout.ap_md1_smem_size) +
		  le32_to_cpu(layout.md1_md3_smem_size);
	c_phys = le64_to_cpu(ccb.ccb_data_buffer_addr);
	c_size = le32_to_cpu(ccb.ccb_data_buffer_size);
	if (!nc_size || !c_size) {
		dev_err(c->dev, "invalid smem sizes: nc=0x%llx c=0x%llx\n",
			nc_size, c_size);
		goto err_tags;
	}
	nc_round = round_down(nc_phys, 0x02000000ULL);
	c_round = round_down(c_phys, 0x00100000ULL);
	m->nc_phys = nc_phys;
	m->nc_size = nc_size;
	m->nc_md_base = T800_CCCI_BANK4_NC_BASE + nc_phys - nc_round;
	m->c_phys = c_phys;
	m->c_size = c_size;
	m->c_md_base = T800_CCCI_BANK4_NC_BASE + cache_off + c_phys - c_round;

	m->nc_vir = t800_map_wc(m->nc_phys, m->nc_size);
	m->c_vir = t800_map_wc(m->c_phys, m->c_size);
	if (!m->nc_vir || !m->c_vir) {
		dev_err(c->dev, "cannot map smem nc=%pa/0x%zx c=%pa/0x%zx\n",
			&m->nc_phys, m->nc_size, &m->c_phys, m->c_size);
		goto err_unmap;
	}

	for (i = 0; i < ARRAY_SIZE(t800_nc_desc); i++) {
		const struct t800_region_desc *d = &t800_nc_desc[i];
		struct t800_region *r = &m->nc[m->nr_nc++];

		r->id = d->id;
		r->offset = d->offset;
		r->size = d->size;
		r->flags = d->flags;
		r->ap_phy = m->nc_phys + d->offset;
		r->ap_vir = m->nc_vir + d->offset;
		r->md_phy = m->nc_md_base + d->offset;
	}
	for (i = 0; i < ARRAY_SIZE(t800_cache_desc); i++) {
		const struct t800_region_desc *d = &t800_cache_desc[i];
		struct t800_region *r = &m->cache[m->nr_cache++];

		r->id = d->id;
		r->offset = d->offset;
		r->size = d->size;
		r->flags = d->flags;
		r->ap_phy = m->c_phys + d->offset;
		r->ap_vir = m->c_vir + d->offset;
		r->md_phy = m->c_md_base + d->offset;
	}
	/*
	 * Cacheable layout for MD_GENERATION 6293, following vendor
	 * ccci_md_config() and collect_ccb_info():
	 *  - CCB_DHL/CCB_MD_MONITOR/CCB_META have their real CCB sizes and
	 *    are packed at offset 0,
	 *  - RAW_DHL/RAW_MDM share the 2M-aligned raw window of c_size-2M,
	 *  - UDC_DESCTAB sits at offset 2M + raw_size with size 0 (UDC is unused),
	 *  - MD_CONSYS and USIP report the raw window at offset 0.
	 */
	if (m->c_size > 2 * 1024 * 1024) {
		u32 raw_size = m->c_size - 2 * 1024 * 1024;
		u32 ccb_dhl_size = 0x70000;
		u32 ccb_mdm_size = 0x8000;
		u32 ccb_meta_off = ccb_dhl_size + ccb_mdm_size;

		for (i = 0; i < m->nr_cache; i++) {
			struct t800_region *r = &m->cache[i];

			switch (r->id) {
			case T800_SMEM_CCB_DHL:
				r->offset = 0;
				r->size = ccb_dhl_size;
				break;
			case T800_SMEM_CCB_MD_MONITOR:
				r->offset = ccb_dhl_size;
				r->size = ccb_mdm_size;
				break;
			case T800_SMEM_CCB_META:
				r->offset = ccb_meta_off;
				r->size = 0x100000;
				break;
			case T800_SMEM_RAW_DHL:
			case T800_SMEM_RAW_MDM:
				r->offset = 2 * 1024 * 1024;
				r->size = raw_size;
				break;
			case T800_SMEM_RAW_UDC_DESCTAB:
				r->offset = 2 * 1024 * 1024 + raw_size;
				r->size = 0;
				break;
			case T800_SMEM_RAW_MD_CONSYS:
			case T800_SMEM_RAW_USIP:
				r->offset = 0;
				r->size = raw_size;
				break;
			default:
				continue;
			}
			r->ap_phy = m->c_phys + r->offset;
			r->ap_vir = m->c_vir + r->offset;
			r->md_phy = m->c_md_base + r->offset;
		}
	}
	dev_info(c->dev,
		 "smem: nc 0x%llx->0x%llx size 0x%zx, cache 0x%llx->0x%llx size 0x%zx, md img 0x%llx/0x%x\n",
		 m->nc_phys, m->nc_md_base, m->nc_size,
		 m->c_phys, m->c_md_base, m->c_size,
		 m->md_img_base, m->md_img_size);
	for (i = 0; i < m->nr_nc; i++)
		dev_dbg(c->dev, "nc region %u: off 0x%x size 0x%x md 0x%llx\n",
			m->nc[i].id, m->nc[i].offset, m->nc[i].size,
			m->nc[i].md_phy);
	return 0;

err_unmap:
	t800_unmap_wc(m->nc_vir);
	t800_unmap_wc(m->c_vir);
	m->nc_vir = NULL;
	m->c_vir = NULL;
err_tags:
	t800_unmap_wc(m->tag_vir);
	m->tag_vir = NULL;
	return -EINVAL;
}

void t800_ccci_mem_exit(struct t800_ccci *c)
{
	struct t800_ccci_mem *m = &c->mem;

	t800_unmap_wc(m->nc_vir);
	t800_unmap_wc(m->c_vir);
	t800_unmap_wc(m->tag_vir);
	memset(m, 0, sizeof(*m));
}
