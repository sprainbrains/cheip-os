// SPDX-License-Identifier: GPL-2.0
/*
 * t800_cam V4L2 capture nodes: CAM_A (MT6771) raw MIPI capture through
 * videobuf2-dma-contig.
 *
 * Two video nodes share the single CAM_A/TG engine: the rear IMX214
 * (1920x1080 RGGB10) and the front OV8858 (1632x1224 BGGR10, 2-lane MIPI).
 * Only one node may stream at a time; the SENINF route and TG geometry are
 * selected when a node starts streaming.
 *
 * CAM_A IMGO outputs RAW10 unpacked into 16-bit little-endian containers,
 * two bytes per sample.
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/videodev2.h>
#include <media/v4l2-ioctl.h>
#include <media/videobuf2-dma-contig.h>

#include "t800_cam_priv.h"

#define T800_CAM_MAX_WIDTH	8192
#define T800_CAM_MAX_HEIGHT	8192

static const struct {
	const char *name;
	u32 width;
	u32 height;
	u32 pixelformat;
} cam_node_info[T800_CAM_SENSORS] = {
	[0] = {
		.name = "rear",
		.width = 4208,
		.height = 3120,
		.pixelformat = V4L2_PIX_FMT_SRGGB10,
	},
	[1] = {
		.name = "front",
		.width = 3264,
		.height = 2448,
		.pixelformat = V4L2_PIX_FMT_SBGGR10,
	},
};

/* Sensor output modes offered by the mainline drivers and the board wiring.
 * rear IMX214: 1080p60 (2x2 binning, full FOV), 4K30, 13 MP30;
 * front OV8858 (2 lanes): 1632x1224@30 and 3264x2448@15. */
static const struct {
	u32 width;
	u32 height;
} cam_modes[T800_CAM_SENSORS][4] = {
	[0] = {
		{ 1920, 1080 },
		{ 3840, 2160 },
		{ 4096, 2304 },
		{ 4208, 3120 },
	},
	[1] = {
		{ 1632, 1224 },
		{ 3264, 2448 },
	},
};

static const unsigned int cam_mode_count[T800_CAM_SENSORS] = { 4, 2 };

static void cam_choose_mode(const struct t800_cam_node *node,
			    u32 req_w, u32 req_h, u32 *mode_w, u32 *mode_h)
{
	unsigned int i, n = cam_mode_count[node->sensor];
	const unsigned int sensor = node->sensor;

	*mode_w = cam_modes[sensor][n - 1].width;
	*mode_h = cam_modes[sensor][n - 1].height;
	/* smallest sensor mode that can hold the requested frame */
	for (i = 0; i < n; i++) {
		if (cam_modes[sensor][i].width >= req_w &&
		    cam_modes[sensor][i].height >= req_h) {
			*mode_w = cam_modes[sensor][i].width;
			*mode_h = cam_modes[sensor][i].height;
			break;
		}
	}
}

static int cam_switch_sensor_mode(struct t800_cam_node *node,
				  u32 mode_w, u32 mode_h)
{
	int (*set_mode)(unsigned int, u32, u32);
	int ret;

	if (node->sensor_w == mode_w && node->sensor_h == mode_h)
		return 0;
	set_mode = symbol_get(t800_camrx_set_sensor_mode);
	if (!set_mode) {
		dev_err(node->cam->dev,
			"%s: t800_camrx mode switch unavailable\n",
			node->name);
		return -ENODEV;
	}
	ret = set_mode(node->sensor, mode_w, mode_h);
	symbol_put(t800_camrx_set_sensor_mode);
	return ret;
}

static struct cam_buffer *to_cam_buffer(struct vb2_v4l2_buffer *vb)
{
	return container_of(vb, struct cam_buffer, vb);
}

/* ------------------------------------------------------------------ */
/* videobuf2                                                           */
/* ------------------------------------------------------------------ */

static int cam_q_setup(struct vb2_queue *q, unsigned int *nbuffers,
		       unsigned int *nplanes, unsigned int sizes[],
		       struct device *alloc_devs[])
{
	struct t800_cam_node *node = vb2_get_drv_priv(q);

	/* Cacheable buffers (dma_alloc_noncontiguous) with explicit cache
	 * maintenance by videobuf2; coherent CMA buffers are uncached on this
	 * SoC and a 4 MB CPU copy takes >10 ms, starving the 60 fps preview. */
	q->non_coherent_mem = 1;

	if (*nplanes)
		return sizes[0] < node->cap_size ? -EINVAL : 0;

	*nplanes = 1;
	sizes[0] = node->cap_size;

	return 0;
}

static int cam_q_buf_prepare(struct vb2_buffer *vb)
{
	struct t800_cam_node *node = vb2_get_drv_priv(vb->vb2_queue);

	if (vb2_plane_size(vb, 0) < node->cap_size) {
		dev_err(node->cam->dev, "%s: buffer too small (%lu < %u)\n",
			node->name, vb2_plane_size(vb, 0), node->cap_size);
		return -EINVAL;
	}

	vb2_set_plane_payload(vb, 0, node->cap_size);

	return 0;
}

static int cam_q_buf_init(struct vb2_buffer *vb)
{
	struct cam_buffer *buf = to_cam_buffer(to_vb2_v4l2_buffer(vb));

	INIT_LIST_HEAD(&buf->node);
	buf->dma = vb2_dma_contig_plane_dma_addr(vb, 0);
	return 0;
}

static void cam_q_buf_queue(struct vb2_buffer *vb)
{
	struct vb2_v4l2_buffer *vbuf = to_vb2_v4l2_buffer(vb);
	struct cam_buffer *buf = to_cam_buffer(vbuf);
	struct t800_cam_node *node = vb2_get_drv_priv(vb->vb2_queue);

	guard(spinlock_irqsave)(&node->qlock);

	if (list_empty(&buf->node))
		list_add_tail(&buf->node, &node->queued);
}

static int cam_q_start(struct vb2_queue *q, unsigned int state)
{
	struct t800_cam_node *node = vb2_get_drv_priv(q);
	struct t800_cam *cam = node->cam;
	struct cam_buffer *buf = NULL;
	unsigned long flags;
	int ret;

	if (READ_ONCE(cam->active_node))
		return -EBUSY;

	spin_lock_irqsave(&node->qlock, flags);
	if (!list_empty(&node->queued)) {
		buf = list_first_entry(&node->queued, struct cam_buffer, node);
		list_del_init(&buf->node);
	}
	spin_unlock_irqrestore(&node->qlock, flags);

	if (!buf) {
		dev_err(cam->dev, "%s: streamon without a queued buffer\n",
			node->name);
		return -EIO;
	}

	ret = t800_cam_hw_select_sensor(cam, node->sensor);
	if (ret) {
		dev_err(cam->dev, "%s: SENINF route selection failed: %d\n",
			node->name, ret);
		spin_lock_irqsave(&node->qlock, flags);
		list_add(&buf->node, &node->queued);
		spin_unlock_irqrestore(&node->qlock, flags);
		return ret;
	}

	t800_cam_hw_ungate(cam);
	t800_cam_hw_reset(cam);
	t800_cam_hw_arm(cam, node, buf->dma);

	node->sequence = 0;
	node->active = buf;
	node->streaming = true;
	WRITE_ONCE(cam->active_node, node);

	t800_cam_hw_start(cam);
	dev_info(cam->dev,
		 "%s capture started %ux%u, %u B/line, buffer dma %pad\n",
		 node->name, node->cap_w, node->cap_h, node->cap_bpl,
		 &buf->dma);

	return 0;
}

static void cam_q_stop(struct vb2_queue *q)
{
	struct t800_cam_node *node = vb2_get_drv_priv(q);
	struct t800_cam *cam = node->cam;
	struct cam_buffer *buf, *tmp, *active;
	unsigned long flags;

	node->streaming = false;
	if (READ_ONCE(cam->active_node) == node)
		WRITE_ONCE(cam->active_node, NULL);
	t800_cam_hw_stop(cam);

	spin_lock_irqsave(&node->qlock, flags);
	active = node->active;
	node->active = NULL;
	list_for_each_entry_safe(buf, tmp, &node->queued, node) {
		list_del_init(&buf->node);
		vb2_buffer_done(&buf->vb.vb2_buf, VB2_BUF_STATE_ERROR);
	}
	spin_unlock_irqrestore(&node->qlock, flags);

	if (active)
		vb2_buffer_done(&active->vb.vb2_buf, VB2_BUF_STATE_ERROR);
}

static const struct vb2_ops cam_qops = {
	.queue_setup		= cam_q_setup,
	.buf_init		= cam_q_buf_init,
	.buf_prepare		= cam_q_buf_prepare,
	.buf_queue		= cam_q_buf_queue,
	.start_streaming	= cam_q_start,
	.stop_streaming		= cam_q_stop,
};

/* ------------------------------------------------------------------ */
/* Frame completion                                                    */
/* ------------------------------------------------------------------ */

/*
 * Called from the CAM_A interrupt handler.  A "pass 1 done" means the DMA
 * wrote the whole frame; hand the buffer to userspace and point the engine at
 * the next queued buffer.  If the queue is empty IMGO is redirected to the
 * scratch buffer so frames are dropped without corrupting the frame just
 * handed to userspace.
 */
void t800_cam_v4l2_isr(struct t800_cam_node *node, u32 status)
{
	struct t800_cam *cam = node->cam;
	struct cam_buffer *done, *next = NULL;
	unsigned long flags;

	if (!(status & CAM_INT_VS))
		return;

	spin_lock_irqsave(&node->qlock, flags);
	done = node->active;
	if (!list_empty(&node->queued)) {
		next = list_first_entry(&node->queued, struct cam_buffer, node);
		list_del_init(&next->node);
	}
	spin_unlock_irqrestore(&node->qlock, flags);

	if (next) {
		/* Base address is loaded at the next frame start; the vendor
		 * does this through the command queue, we write it directly.
		 */
		t800_cam_hw_set_base(cam, next->dma);
	} else if (cam->starve_virt) {
		/* All buffers are with userspace/downstream: steer IMGO away
		 * from the buffer we are about to hand over instead of
		 * scribbling over it until a buffer is queued again.
		 */
		t800_cam_hw_set_base(cam, cam->starve_dma);
	}

	if (done) {
		struct vb2_v4l2_buffer *vbuf = &done->vb;

		vbuf->sequence = node->sequence++;
		vbuf->field = V4L2_FIELD_NONE;
		vbuf->flags |= V4L2_BUF_FLAG_DONE;
		vb2_set_plane_payload(&vbuf->vb2_buf, 0, node->cap_size);
		vb2_buffer_done(&vbuf->vb2_buf,
				(next || !(status & CAM_INT_ERR_MASK)) ?
				VB2_BUF_STATE_DONE : VB2_BUF_STATE_ERROR);
	}

	node->active = next;

	if (!next)
		dev_info_ratelimited(cam->dev,
			"%s: frame #%u done, no free buffer queued\n",
			node->name, node->sequence);
}

/* ------------------------------------------------------------------ */
/* V4L2 ioctls                                                         */
/* ------------------------------------------------------------------ */

static int cam_vidioc_querycap(struct file *file, void *priv,
			       struct v4l2_capability *cap)
{
	struct t800_cam_node *node = video_drvdata(file);

	strscpy((char *)cap->driver, KBUILD_MODNAME, sizeof(cap->driver));
	snprintf((char *)cap->card, sizeof(cap->card), "MT6771 CAM_A raw %s",
		 node->name);
	snprintf((char *)cap->bus_info, sizeof(cap->bus_info),
		 "platform:t800-cam:%s", node->name);

	return 0;
}

static int cam_vidioc_enum_fmt(struct file *file, void *priv,
			       struct v4l2_fmtdesc *f)
{
	struct t800_cam_node *node = video_drvdata(file);

	if (f->index)
		return -EINVAL;

	f->pixelformat = node->pixelformat;

	return 0;
}

static void cam_fill_pix(struct t800_cam_node *node,
			 struct v4l2_pix_format *pix)
{
	pix->width = node->cap_w;
	pix->height = node->cap_h;
	pix->field = V4L2_FIELD_NONE;
	pix->pixelformat = node->pixelformat;
	pix->colorspace = V4L2_COLORSPACE_RAW;
	pix->bytesperline = node->cap_bpl;
	pix->sizeimage = node->cap_size;
}

static void cam_clamp_size(struct t800_cam_node *node,
			   struct v4l2_pix_format *pix, u32 mode_w, u32 mode_h)
{
	u32 width = pix->width ? pix->width : mode_w;
	u32 height = pix->height ? pix->height : mode_h;

	/*
	 * A frame matching a sensor mode selects that mode; a smaller size
	 * is a centred crop from the smallest mode that can hold it.  Even
	 * sizes keep the Bayer phase of the top-left pixel.
	 */
	width = clamp_t(u32, width, 16, mode_w) & ~1u;
	height = clamp_t(u32, height, 16, mode_h) & ~1u;
	pix->width = width;
	pix->height = height;
	pix->field = V4L2_FIELD_NONE;
	pix->pixelformat = node->pixelformat;
	pix->colorspace = V4L2_COLORSPACE_RAW;
	pix->bytesperline = width * 2;	/* 16-bit container per sample */
	pix->sizeimage = pix->bytesperline * height;
}

static int cam_vidioc_try_fmt(struct file *file, void *priv,
			      struct v4l2_format *f)
{
	struct t800_cam_node *node = video_drvdata(file);
	u32 req_w = f->fmt.pix.width ? f->fmt.pix.width : node->sensor_w;
	u32 req_h = f->fmt.pix.height ? f->fmt.pix.height : node->sensor_h;
	u32 mode_w, mode_h;

	cam_choose_mode(node, req_w, req_h, &mode_w, &mode_h);
	cam_clamp_size(node, &f->fmt.pix, mode_w, mode_h);

	return 0;
}

static int cam_vidioc_enum_framesizes(struct file *file, void *priv,
				      struct v4l2_frmsizeenum *fsize)
{
	struct t800_cam_node *node = video_drvdata(file);

	if (fsize->index)
		return -EINVAL;
	if (fsize->pixel_format != node->pixelformat)
		return -EINVAL;

	fsize->type = V4L2_FRMSIZE_TYPE_STEPWISE;
	fsize->stepwise.min_width = 16;
	fsize->stepwise.max_width =
		cam_modes[node->sensor][cam_mode_count[node->sensor] - 1].width;
	fsize->stepwise.step_width = 2;
	fsize->stepwise.min_height = 16;
	fsize->stepwise.max_height =
		cam_modes[node->sensor][cam_mode_count[node->sensor] - 1].height;
	fsize->stepwise.step_height = 2;

	return 0;
}

static int cam_vidioc_g_fmt(struct file *file, void *priv,
			    struct v4l2_format *f)
{
	cam_fill_pix(video_drvdata(file), &f->fmt.pix);

	return 0;
}

static int cam_vidioc_s_fmt(struct file *file, void *priv,
			    struct v4l2_format *f)
{
	struct t800_cam_node *node = video_drvdata(file);
	u32 req_w = f->fmt.pix.width ? f->fmt.pix.width : node->sensor_w;
	u32 req_h = f->fmt.pix.height ? f->fmt.pix.height : node->sensor_h;
	u32 mode_w, mode_h;
	int ret;

	if (vb2_is_streaming(&node->vbq))
		return -EBUSY;

	cam_choose_mode(node, req_w, req_h, &mode_w, &mode_h);
	ret = cam_switch_sensor_mode(node, mode_w, mode_h);
	if (ret) {
		dev_err(node->cam->dev, "%s: cannot switch sensor to %ux%u: %d\n",
			node->name, mode_w, mode_h, ret);
		return ret;
	}
	node->sensor_w = mode_w;
	node->sensor_h = mode_h;
	cam_clamp_size(node, &f->fmt.pix, mode_w, mode_h);
	node->cap_w = f->fmt.pix.width;
	node->cap_h = f->fmt.pix.height;
	node->cap_x = ((node->sensor_w - node->cap_w) / 2) & ~1u;
	node->cap_y = ((node->sensor_h - node->cap_h) / 2) & ~1u;
	node->cap_bpl = f->fmt.pix.bytesperline;
	node->cap_size = f->fmt.pix.sizeimage;

	return 0;
}

static const struct v4l2_ioctl_ops cam_ioctl_ops = {
	.vidioc_querycap		= cam_vidioc_querycap,
	.vidioc_enum_fmt_vid_cap	= cam_vidioc_enum_fmt,
	.vidioc_try_fmt_vid_cap		= cam_vidioc_try_fmt,
	.vidioc_g_fmt_vid_cap		= cam_vidioc_g_fmt,
	.vidioc_s_fmt_vid_cap		= cam_vidioc_s_fmt,
	.vidioc_enum_framesizes		= cam_vidioc_enum_framesizes,

	.vidioc_reqbufs			= vb2_ioctl_reqbufs,
	.vidioc_create_bufs		= vb2_ioctl_create_bufs,
	.vidioc_querybuf		= vb2_ioctl_querybuf,
	.vidioc_qbuf			= vb2_ioctl_qbuf,
	.vidioc_dqbuf			= vb2_ioctl_dqbuf,
	.vidioc_expbuf			= vb2_ioctl_expbuf,
	.vidioc_prepare_buf		= vb2_ioctl_prepare_buf,
	.vidioc_streamon		= vb2_ioctl_streamon,
	.vidioc_streamoff		= vb2_ioctl_streamoff,
};

static const struct v4l2_file_operations cam_fops = {
	.owner		= THIS_MODULE,
	.unlocked_ioctl	= video_ioctl2,
	.open		= v4l2_fh_open,
	.release	= vb2_fop_release,
	.poll		= vb2_fop_poll,
	.mmap		= vb2_fop_mmap,
	.read		= vb2_fop_read,
};

/* ------------------------------------------------------------------ */
/* Register / unregister                                               */
/* ------------------------------------------------------------------ */

static void cam_unregister_node(struct t800_cam_node *node)
{
	if (video_is_registered(&node->vdev))
		video_unregister_device(&node->vdev);
	vb2_queue_release(&node->vbq);
}

int t800_cam_v4l2_register(struct t800_cam *cam)
{
	unsigned int i;
	int ret;

	ret = v4l2_device_register(cam->dev, &cam->v4l2_dev);
	if (ret)
		return ret;

	for (i = 0; i < T800_CAM_SENSORS; i++) {
		struct t800_cam_node *node = &cam->nodes[i];
		struct vb2_queue *q = &node->vbq;
		u32 w = cam_node_info[i].width;
		u32 h = cam_node_info[i].height;

		node->cam = cam;
		node->sensor = i;
		node->name = cam_node_info[i].name;
		node->pixelformat = cam_node_info[i].pixelformat;
		/* sensor starts in the preview mode selected by t800_camrx */
		node->sensor_w = i == 0 ? 1920 : 1632;
		node->sensor_h = i == 0 ? 1080 : 1224;
		node->cap_w = node->sensor_w;
		node->cap_h = node->sensor_h;
		node->cap_x = 0;
		node->cap_y = 0;
		node->cap_bpl = node->cap_w * 2;
		node->cap_size = node->cap_bpl * node->cap_h;
		spin_lock_init(&node->qlock);
		INIT_LIST_HEAD(&node->queued);

		q->type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		q->io_modes = VB2_MMAP | VB2_DMABUF | VB2_READ;
		q->lock = &cam->vb_lock;
		q->drv_priv = node;
		q->buf_struct_size = sizeof(struct cam_buffer);
		q->ops = &cam_qops;
		q->mem_ops = &vb2_dma_contig_memops;
		q->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;
		q->allow_cache_hints = 1;
		q->min_queued_buffers = 1;
		q->dev = cam->dev;

		ret = vb2_queue_init(q);
		if (ret) {
			dev_err(cam->dev, "%s: vb2_queue_init failed: %d\n",
				node->name, ret);
			goto err_nodes;
		}

		node->vdev.fops = &cam_fops;
		node->vdev.ioctl_ops = &cam_ioctl_ops;
		node->vdev.release = video_device_release_empty;
		node->vdev.lock = &cam->vb_lock;
		node->vdev.v4l2_dev = &cam->v4l2_dev;
		node->vdev.queue = q;
		node->vdev.device_caps = V4L2_CAP_VIDEO_CAPTURE |
					 V4L2_CAP_STREAMING;
		video_set_drvdata(&node->vdev, node);

		ret = video_register_device(&node->vdev, VFL_TYPE_VIDEO, -1);
		if (ret) {
			dev_err(cam->dev, "%s: video_register_device failed: %d\n",
				node->name, ret);
			vb2_queue_release(q);
			goto err_nodes;
		}

		dev_info(cam->dev, "%s capture node %s, %ux%u, %u B/line\n",
			 node->name, video_device_node_name(&node->vdev),
			 node->cap_w, node->cap_h, node->cap_bpl);
	}

	return 0;

err_nodes:
	while (i--)
		cam_unregister_node(&cam->nodes[i]);
	v4l2_device_unregister(&cam->v4l2_dev);
	return ret;
}

void t800_cam_v4l2_unregister(struct t800_cam *cam)
{
	unsigned int i;

	for (i = 0; i < T800_CAM_SENSORS; i++)
		cam_unregister_node(&cam->nodes[i]);
	v4l2_device_unregister(&cam->v4l2_dev);
}
