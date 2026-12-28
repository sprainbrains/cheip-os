// SPDX-License-Identifier: GPL-2.0
/*
 * t800_cam V4L2 capture node: CAM_A (MT6771) raw MIPI capture through
 * videobuf2-dma-contig.
 *
 * The sensor side (seninf front-end, MIPI timing) is programmed separately
 * from userspace; this node only owns the capture engine and its buffers.
 * CAM_A IMGO outputs RAW10 unpacked into 16-bit little-endian containers
 * (V4L2_PIX_FMT_SRGGB10), 3840 bytes per 1920-pixel line.
 */

#include <linux/module.h>
#include <linux/slab.h>
#include <linux/videodev2.h>
#include <media/v4l2-ioctl.h>
#include <media/videobuf2-dma-contig.h>

#include "t800_cam_priv.h"

#define T800_CAM_PIXFORMAT	V4L2_PIX_FMT_SRGGB10
#define T800_CAM_MAX_WIDTH	8192
#define T800_CAM_MAX_HEIGHT	8192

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
	struct t800_cam *cam = vb2_get_drv_priv(q);

	if (*nplanes)
		return sizes[0] < cam->cap_size ? -EINVAL : 0;

	*nplanes = 1;
	sizes[0] = cam->cap_size;

	return 0;
}

static int cam_q_buf_prepare(struct vb2_buffer *vb)
{
	struct t800_cam *cam = vb2_get_drv_priv(vb->vb2_queue);

	if (vb2_plane_size(vb, 0) < cam->cap_size) {
		dev_err(cam->dev, "buffer too small (%lu < %u)\n",
			vb2_plane_size(vb, 0), cam->cap_size);
		return -EINVAL;
	}

	vb2_set_plane_payload(vb, 0, cam->cap_size);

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
	struct t800_cam *cam = vb2_get_drv_priv(vb->vb2_queue);

	guard(spinlock_irqsave)(&cam->qlock);

	if (list_empty(&buf->node))
		list_add_tail(&buf->node, &cam->queued);
}

static int cam_q_start(struct vb2_queue *q, unsigned int state)
{
	struct t800_cam *cam = vb2_get_drv_priv(q);
	struct cam_buffer *buf = NULL;
	unsigned long flags;

	spin_lock_irqsave(&cam->qlock, flags);
	if (!list_empty(&cam->queued)) {
		buf = list_first_entry(&cam->queued, struct cam_buffer, node);
		list_del_init(&buf->node);
	}
	spin_unlock_irqrestore(&cam->qlock, flags);

	if (!buf) {
		dev_err(cam->dev, "streamon without a queued buffer\n");
		return -EIO;
	}

	t800_cam_hw_ungate(cam);
	t800_cam_hw_reset(cam);
	t800_cam_hw_arm(cam, buf->dma);

	cam->sequence = 0;
	cam->active = buf;
	cam->streaming = true;

	t800_cam_hw_start(cam);
	dev_info(cam->dev, "capture started %ux%u, %u B/line, buffer dma %pad\n",
		 cam->cap_w, cam->cap_h, cam->cap_bpl, &buf->dma);

	return 0;
}

static void cam_q_stop(struct vb2_queue *q)
{
	struct t800_cam *cam = vb2_get_drv_priv(q);
	struct cam_buffer *buf, *tmp, *active;
	unsigned long flags;

	cam->streaming = false;
	t800_cam_hw_stop(cam);

	spin_lock_irqsave(&cam->qlock, flags);
	active = cam->active;
	cam->active = NULL;
	list_for_each_entry_safe(buf, tmp, &cam->queued, node) {
		list_del_init(&buf->node);
		vb2_buffer_done(&buf->vb.vb2_buf, VB2_BUF_STATE_ERROR);
	}
	spin_unlock_irqrestore(&cam->qlock, flags);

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
void t800_cam_v4l2_isr(struct t800_cam *cam, u32 status)
{
	struct cam_buffer *done, *next = NULL;
	unsigned long flags;

	if (!(status & CAM_INT_VS))
		return;

	spin_lock_irqsave(&cam->qlock, flags);
	done = cam->active;
	if (!list_empty(&cam->queued)) {
		next = list_first_entry(&cam->queued, struct cam_buffer, node);
		list_del_init(&next->node);
	}
	spin_unlock_irqrestore(&cam->qlock, flags);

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

		vbuf->sequence = cam->sequence++;
		vbuf->field = V4L2_FIELD_NONE;
		vbuf->flags |= V4L2_BUF_FLAG_DONE;
		vb2_set_plane_payload(&vbuf->vb2_buf, 0, cam->cap_size);
		vb2_buffer_done(&vbuf->vb2_buf,
				(next || !(status & CAM_INT_ERR_MASK)) ?
				VB2_BUF_STATE_DONE : VB2_BUF_STATE_ERROR);
	}

	cam->active = next;

	if (!next)
		dev_info_ratelimited(cam->dev,
			"frame #%u done, no free buffer queued\n",
			cam->sequence);
}

/* ------------------------------------------------------------------ */
/* V4L2 ioctls                                                         */
/* ------------------------------------------------------------------ */

static int cam_vidioc_querycap(struct file *file, void *priv,
			       struct v4l2_capability *cap)
{
	strscpy((char *)cap->driver, KBUILD_MODNAME, sizeof(cap->driver));
	strscpy((char *)cap->card, "MT6771 CAM_A raw", sizeof(cap->card));
	strscpy((char *)cap->bus_info, "platform:t800-cam", sizeof(cap->bus_info));

	return 0;
}

static int cam_vidioc_enum_fmt(struct file *file, void *priv,
			       struct v4l2_fmtdesc *f)
{
	if (f->index)
		return -EINVAL;

	f->pixelformat = T800_CAM_PIXFORMAT;

	return 0;
}

static void cam_fill_pix(struct t800_cam *cam, struct v4l2_pix_format *pix)
{
	pix->width = cam->cap_w;
	pix->height = cam->cap_h;
	pix->field = V4L2_FIELD_NONE;
	pix->pixelformat = T800_CAM_PIXFORMAT;
	pix->colorspace = V4L2_COLORSPACE_RAW;
	pix->bytesperline = cam->cap_bpl;
	pix->sizeimage = cam->cap_size;
}

static void cam_clamp_size(struct v4l2_pix_format *pix)
{
	u32 width = pix->width ? pix->width : 1920;
	u32 height = pix->height ? pix->height : 1080;

	/*
	 * The sensor mode is fixed at 1920x1080; a smaller size is a
	 * centred crop, so the preview can read fewer pixels than a still.
	 * Even sizes keep the Bayer phase (RGGB) of the top-left pixel.
	 */
	width = clamp_t(u32, width, 16, 1920) & ~1u;
	height = clamp_t(u32, height, 16, 1080) & ~1u;
	pix->width = width;
	pix->height = height;
	pix->field = V4L2_FIELD_NONE;
	pix->pixelformat = T800_CAM_PIXFORMAT;
	pix->colorspace = V4L2_COLORSPACE_RAW;
	pix->bytesperline = width * 2;	/* 16-bit container per sample */
	pix->sizeimage = pix->bytesperline * height;
}

static int cam_vidioc_try_fmt(struct file *file, void *priv,
			      struct v4l2_format *f)
{
	cam_clamp_size(&f->fmt.pix);

	return 0;
}

static int cam_vidioc_enum_framesizes(struct file *file, void *priv,
				      struct v4l2_frmsizeenum *fsize)
{
	if (fsize->index)
		return -EINVAL;
	if (fsize->pixel_format != T800_CAM_PIXFORMAT)
		return -EINVAL;

	fsize->type = V4L2_FRMSIZE_TYPE_STEPWISE;
	fsize->stepwise.min_width = 16;
	fsize->stepwise.max_width = 1920;
	fsize->stepwise.step_width = 2;
	fsize->stepwise.min_height = 16;
	fsize->stepwise.max_height = 1080;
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
	struct t800_cam *cam = video_drvdata(file);

	if (vb2_is_streaming(&cam->vbq))
		return -EBUSY;

	cam_clamp_size(&f->fmt.pix);
	cam->cap_w = f->fmt.pix.width;
	cam->cap_h = f->fmt.pix.height;
	cam->cap_x = ((1920 - cam->cap_w) / 2) & ~1u;
	cam->cap_y = ((1080 - cam->cap_h) / 2) & ~1u;
	cam->cap_bpl = f->fmt.pix.bytesperline;
	cam->cap_size = f->fmt.pix.sizeimage;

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

int t800_cam_v4l2_register(struct t800_cam *cam)
{
	struct vb2_queue *q = &cam->vbq;
	int ret;

	ret = v4l2_device_register(cam->dev, &cam->v4l2_dev);
	if (ret)
		return ret;

	q->type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	q->io_modes = VB2_MMAP | VB2_DMABUF | VB2_READ;
	q->lock = &cam->vb_lock;
	q->drv_priv = cam;
	q->buf_struct_size = sizeof(struct cam_buffer);
	q->ops = &cam_qops;
	q->mem_ops = &vb2_dma_contig_memops;
	q->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;
	q->min_queued_buffers = 1;
	q->dev = cam->dev;

	ret = vb2_queue_init(q);
	if (ret) {
		dev_err(cam->dev, "vb2_queue_init failed: %d\n", ret);
		v4l2_device_unregister(&cam->v4l2_dev);
		return ret;
	}

	cam->vdev.fops = &cam_fops;
	cam->vdev.ioctl_ops = &cam_ioctl_ops;
	cam->vdev.release = video_device_release_empty;
	cam->vdev.lock = &cam->vb_lock;
	cam->vdev.v4l2_dev = &cam->v4l2_dev;
	cam->vdev.queue = q;
	cam->vdev.device_caps = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING;
	video_set_drvdata(&cam->vdev, cam);

	ret = video_register_device(&cam->vdev, VFL_TYPE_VIDEO, -1);
	if (ret) {
		dev_err(cam->dev, "video_register_device failed: %d\n", ret);
		v4l2_device_unregister(&cam->v4l2_dev);
		return ret;
	}

	dev_info(cam->dev, "capture node %s, %ux%u, %u B/line\n",
		 video_device_node_name(&cam->vdev), cam->cap_w, cam->cap_h,
		 cam->cap_bpl);

	return 0;
}

void t800_cam_v4l2_unregister(struct t800_cam *cam)
{
	if (video_is_registered(&cam->vdev))
		video_unregister_device(&cam->vdev);
	v4l2_device_unregister(&cam->v4l2_dev);
}
