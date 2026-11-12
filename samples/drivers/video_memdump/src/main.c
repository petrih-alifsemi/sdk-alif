/*
 * Copyright (C) 2026 Alif Semiconductor.
 * SPDX-License-Identifier: Apache-2.0
 *
 * OV5640 JPEG capture with a memory dump instead of USB.
 *
 * This is the no-USB sibling of video_usbout_uvc. The camera pipeline and the
 * capture/validation logic are identical, but there is no USB device stack:
 * each captured JPEG is dumped straight from the DTCM capture buffer over the
 * console (framed hex, plus its address/size for a debugger memory dump). That
 * lets the HE core run the aggressive scaled-HFRC 38.4 MHz profile that broke
 * USB high-speed enumeration in video_usbout_uvc — with USB out of the picture
 * the PLL is no longer required, so the low-clock capture can be exercised and
 * inspected in isolation.
 */

#include "sys/errno.h"
#include "sys/unistd.h"
#include <zephyr/kernel.h>
#include <zephyr/cpu_freq/cpu_freq.h>
#include <zephyr/cpu_freq/pstate.h>
#include <zephyr/devicetree.h>
#include <zephyr/device.h>
#include <zephyr/drivers/video.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/drivers/timer/system_timer.h>
#include <zephyr/cache.h>
#include <zephyr/console/console.h>
#include <soc_common.h>
#include <se_service.h>
#include <string.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(video_memdump, LOG_LEVEL_INF);

#define CPU_LOW_NODE DT_ALIAS(cpu_clk_low)
#define CPU_HIGH_NODE DT_ALIAS(cpu_clk_high)

#if !DT_NODE_EXISTS(CPU_LOW_NODE) || !DT_NODE_EXISTS(CPU_HIGH_NODE)
#error "Missing CPU clock profile aliases cpu_clk_low and cpu_clk_high"
#endif

/* Declared capture geometry (full-resolution OV5640 JPEG). */
#define FRAME_WIDTH  2592U
#define FRAME_HEIGHT 1944U

/*
 * JPEG capture buffer size, maximised for this board. The buffer is carved
 * from the video pool in the NON_SECURE0 region. This value is bounded by
 * CONFIG_VIDEO_BUFFER_POOL_SZ_MAX (board .conf), which must be this plus
 * ~1.5 KB for k_heap block headers / alignment overhead. Keep both in sync.
 * See the .overlay for the DTCM memory budget.
 */
#define JPEG_CAPTURE_MAX_BYTES (672U * 1024U)

/*
 * Sanity floor for a captured full-resolution JPEG. A real 2592x1944 frame is
 * far larger than this; anything smaller indicates a truncated/garbled capture
 * (e.g. find_jpeg_size latched onto an early false EOI) and is dropped.
 */
#define JPEG_MIN_VALID_BYTES (8U * 1024U)

/*
 * Alignment of the capture buffer in DTCM. The CPI/LPCAM driver only requires
 * 8-byte alignment for the AXI frame address, but on enqueue it does a
 * sys_cache_data_flush_and_invd_range() over the whole buffer. Over-aligning
 * the start to 128 bytes (and JPEG_CAPTURE_MAX_BYTES is a multiple of 128, so
 * the end lands on a boundary too) keeps that cache maintenance from touching
 * neighbouring heap metadata in the NON_SECURE0 region.
 */
#define CAPTURE_BUF_ALIGN 128U

/*
 * Upper bound on how long a single snapshot capture may take. A real capture
 * completes within a few sensor frame periods; the generous 2 s ceiling only
 * trips when the CPI driver dropped the frame as corrupt and never delivered a
 * buffer. Without it, video_dequeue(K_FOREVER) would block forever.
 */
#define CAPTURE_TIMEOUT K_MSEC(2000)

/*
 * OV5640 JPEG VFIFO overflow status register. A non-zero value means the
 * sensor's internal JPEG FIFO overflowed while emitting the frame: it then
 * drops entropy-coded bytes mid/late in the image yet still appends a valid
 * EOI marker. Logged per frame so the low-clock capture can be checked for
 * sensor-side JFIFO overflow.
 */
#define OV5640_JFIFO_OVERFLOW_REG 0x4417U

static void log_jfifo_overflow(void)
{
	static const struct i2c_dt_spec ov5640_i2c =
		I2C_DT_SPEC_GET(DT_ALIAS(camera));
	uint8_t addr_buf[2] = {
		(uint8_t)(OV5640_JFIFO_OVERFLOW_REG >> 8),
		(uint8_t)(OV5640_JFIFO_OVERFLOW_REG & 0xFF),
	};
	uint8_t val = 0;
	int ret;

	ret = i2c_write_read_dt(&ov5640_i2c, addr_buf, sizeof(addr_buf),
				&val, sizeof(val));
	if (ret) {
		LOG_ERR("OV5640 JFIFO overflow read failed: %d", ret);
		return;
	}

	if (val != 0) {
		LOG_WRN("OV5640 JFIFO OVERFLOW: reg 0x4417 = 0x%02x "
			"(sensor dropped JPEG entropy bytes this frame)", val);
	} else {
		/* LOG_INF("OV5640 JFIFO ok: reg 0x4417 = 0x%02x", val); */
	}
}

/*
 * Determine the compressed size of a captured JPEG frame.
 *
 * The CPI stores a fixed window (pitch × rows), larger than the JPEG. The
 * OV5640 fills the remainder with VFIFO dummy bytes, which are 0xFF as well
 * as 0x00, so the buffer does not end on the EOI marker. Entropy-coded data
 * stuffs a literal 0xFF as 0xFF 0x00, so the last 0xFF 0xD9 in the window is
 * the real end marker.
 *
 * Returns the JPEG length, or -EIO if the buffer does not start with SOI or
 * contains no EOI (truncated / garbled frame).
 */
static int find_jpeg_size(const uint8_t *bytes, size_t bsize)
{
	size_t i;

	if (bsize < 4 || bytes[0] != 0xFF || bytes[1] != 0xD8) {
		LOG_ERR("No JPEG SOI marker (got %02x %02x)",
			bytes[0], bytes[1]);
		return -EIO;
	}

	for (i = bsize - 1; i > 1; i--) {
		if (bytes[i] == 0xD9 && bytes[i - 1] == 0xFF) {
			return (int)(i + 1);
		}
	}

	LOG_ERR("No JPEG EOI in %zu byte buffer (tail %02x %02x %02x %02x)",
		bsize, bytes[bsize - 4], bytes[bsize - 3],
		bytes[bsize - 2], bytes[bsize - 1]);
	return -EIO;
}

/*
 * Capture one JPEG frame into buf. The OV5640 JPEG path runs the CPI in
 * snapshot mode (one frame per stream_start/stop). On success buf->bytesused
 * holds the compressed JPEG size.
 */
static int capture_one_jpeg(const struct device *video,
			    struct video_buffer *buf, size_t bsize)
{
	struct video_buffer *vbuf;
	int jpeg_size;
	int ret;

	/* Zero first so a truncated frame has no stale EOI to fool find_jpeg_size. */
	memset(buf->buffer, 0, bsize);

	LOG_INF("Start capture");

	ret = video_enqueue(video, VIDEO_EP_OUT, buf);
	if (ret) {
		LOG_ERR("Unable to enqueue buf: %d", ret);
		return ret;
	}

	ret = video_stream_start(video);
	if (ret) {
		LOG_ERR("Unable to start capture: %d", ret);
		return ret;
	}

	ret = video_dequeue(video, VIDEO_EP_OUT, &vbuf, CAPTURE_TIMEOUT);
	if (ret == -EAGAIN) {
		LOG_WRN("Capture timed out; driver dropped the frame, reclaiming");
		log_jfifo_overflow();
		video_stream_stop(video);
		video_flush(video, VIDEO_EP_OUT, false);
		while (video_dequeue(video, VIDEO_EP_OUT, &vbuf, K_NO_WAIT) == 0) {
			/* Drain the reclaimed buffer so it can be re-enqueued. */
		}
		return -EAGAIN;
	}
	if (ret) {
		LOG_ERR("Unable to dequeue video buf: %d", ret);
		return ret;
	}

	/* CPI does cache maintenance only on enqueue; invalidate so the CPU
	 * reads the freshly DMA'd JPEG rather than stale cache lines. */
	sys_cache_data_invd_range(vbuf->buffer, bsize);

	LOG_INF("End capture");

	log_jfifo_overflow();

	jpeg_size = find_jpeg_size(vbuf->buffer, bsize);
	if (jpeg_size < 0 || jpeg_size < (int)JPEG_MIN_VALID_BYTES) {
		video_flush(video, VIDEO_EP_OUT, false);
		video_stream_stop(video);
		return (jpeg_size < 0) ? jpeg_size : -EIO;
	}

	vbuf->bytesused = jpeg_size;

	video_flush(video, VIDEO_EP_OUT, false);
	ret = video_stream_stop(video);
	if (ret) {
		LOG_ERR("Unable to stop capture: %d", ret);
	}
	return 0;
}

#ifdef CONFIG_VIDEO_MEMDUMP_HEX_CONSOLE
/*
 * Dump the captured JPEG from memory over the console. The frame is framed
 * with markers and its size so a host script can extract it from the serial
 * log, e.g.:
 *
 *   python3 - <<'EOF'
 *   import re,sys
 *   t=open('capture.log').read()
 *   m=re.search(r'==JPEG_BEGIN size=(\d+)==\n(.*?)\n==JPEG_END==', t, re.S)
 *   open('frame.jpg','wb').write(bytes.fromhex(re.sub(r'\s','',m.group(2))))
 *   EOF
 */
static void dump_jpeg_hex(const uint8_t *data, size_t len)
{
	printk("==JPEG_BEGIN size=%zu==\n", len);
	for (size_t i = 0; i < len; i++) {
		printk("%02x", data[i]);
		if ((i & 0x3FU) == 0x3FU) {
			printk("\n");
		}
	}
	printk("\n==JPEG_END==\n");
}
#endif

/* HE_CAMERA_PIXCLK divides the HE clock. Divider must be >= 2. */
#define XVCLK_DIV 4

#if XVCLK_DIV < 2
#error "XVCLK_DIV must be >= 2"
#endif

extern int alif_cam_restore_pins(const struct device *dev);

static void program_xvclk(void)
{
	sys_write32(0x1 + (XVCLK_DIV << 16), M55HE_CFG_HE_CAMERA_PIXCLK);
}

static int app_set_parameters(void)
{
	/* LPCAM pixel clock and OV5640 enable-buffer GPIO. */
	program_xvclk();

	const struct gpio_dt_spec cam_enbuf =
		GPIO_DT_SPEC_GET(DT_NODELABEL(cam_enbuf), enable_gpios);

	gpio_pin_configure_dt(&cam_enbuf, GPIO_OUTPUT_ACTIVE);

	LOG_INF("BOOT TIME: CPU Clock is %u Hz", sys_clock_hw_cycles_per_sec());

	return 0;
}
SYS_INIT(app_set_parameters, PRE_KERNEL_1, 46);

static int init_if_needed(const struct device *dev)
{
	int ret;

	if (device_is_ready(dev)) {
		return 0;
	}

	ret = device_init(dev);
	if (ret) {
		LOG_ERR("%s init failed: %d", dev->name, ret);
		return ret;
	}

	return 0;
}

#if DT_NODE_EXISTS(DT_CHOSEN(zephyr_console))
/* Console RX left in the FIFO makes uart2 PM suspend return -EBUSY. */
static void drain_console_rx(void)
{
	const struct device *uart = DEVICE_DT_GET(DT_CHOSEN(zephyr_console));
	unsigned char c;

	if (!device_is_ready(uart)) {
		return;
	}

	while (uart_poll_in(uart, &c) == 0) {
	}
}
#else
#define drain_console_rx()
#endif

static int change_cpu_freq(const bool high)
{
	int ret;

	drain_console_rx();

	if (high) {
		ret = cpu_freq_pstate_set(PSTATE_DT_GET(CPU_HIGH_NODE));
	} else {
		ret = cpu_freq_pstate_set(PSTATE_DT_GET(CPU_LOW_NODE));
	}

	/*
	 * uart_ahi resumes after the LPCAM and remuxes P4_1/P4_2 (D1/D2)
	 * to the AHI trace. Put the camera pads back once every dependent
	 * has resumed. Also rewrite XVCLK in case the pstate cleared it.
	 */
	alif_cam_restore_pins(DEVICE_DT_GET_ONE(alif_cam));
	program_xvclk();

	if (ret) {
		LOG_ERR("Unable to set CPU frequency: %d", ret);
		return -1;
	}

	LOG_INF("CPU frequency changed to %u Hz", sys_clock_hw_cycles_per_sec());

	return 0;
}

static void dump_clocks(void)
{
	uint32_t hz;

	se_service_clock_setting_get(CLOCK_SETTING_EXTSYS1_FREQ, &hz);

	LOG_DBG("CPU Clock is %u Hz. from SE: %u",
		sys_clock_hw_cycles_per_sec(), hz);

	se_service_clock_setting_get(CLOCK_SETTING_HFOSC_FREQ, &hz);
	LOG_DBG("HFOSC Clock is %u", hz);
	se_service_clock_setting_get(CLOCK_SETTING_AXI_FREQ, &hz);
	LOG_DBG("AXI Clock is %u", hz);
	se_service_clock_setting_get(CLOCK_SETTING_AHB_FREQ, &hz);
	LOG_DBG("AHB Clock is %u", hz);
	se_service_clock_setting_get(CLOCK_SETTING_APB_FREQ, &hz);
	LOG_DBG("APB Clock is %u", hz);
	se_service_clock_setting_get(CLOCK_SETTING_SYSREF_FREQ, &hz);
	LOG_DBG("SYSREF Clock is %u", hz);
}

int main(void)
{
	struct video_format fmt = { 0 };
	struct video_caps caps;
	const struct device *video = DEVICE_DT_GET_ONE(alif_cam);
	struct video_buffer *buf;
	size_t bsize;
	int ret;
	int i = 0;

	dump_clocks();

	/* Initialize I2C bus for camera configuration */
	init_if_needed(DEVICE_DT_GET(DT_PARENT(DT_ALIAS(camera))));
	/* Initialize camera itself */
	init_if_needed(DEVICE_DT_GET(DT_ALIAS(camera)));
	/* Initialize CPI */
	init_if_needed(video);

	if (video_get_caps(video, VIDEO_EP_OUT, &caps)) {
		LOG_ERR("Unable to retrieve video capabilities");
		return -1;
	}

	while (caps.format_caps[i].pixelformat) {
		const struct video_format_cap *fcap = &caps.format_caps[i];

		if (fcap->pixelformat == VIDEO_PIX_FMT_JPEG) {
			fmt.pixelformat = VIDEO_PIX_FMT_JPEG;
			fmt.width = FRAME_WIDTH;
			fmt.height = FRAME_HEIGHT;
		}
		i++;
	}

	if (fmt.pixelformat == 0) {
		LOG_ERR("JPEG pixel format not advertised by sensor.");
		return -1;
	}

	fmt.pitch = fmt.width;

	ret = video_set_format(video, VIDEO_EP_OUT, &fmt);
	if (ret) {
		LOG_ERR("Failed to set video format: %d", ret);
		return -1;
	}
	LOG_INF("- format: JPEG %ux%u", fmt.width, fmt.height);

	bsize = MIN((size_t)JPEG_CAPTURE_MAX_BYTES,
		    (size_t)fmt.width * fmt.height);

	buf = video_buffer_aligned_alloc(bsize, CAPTURE_BUF_ALIGN, K_NO_WAIT);
	if (buf == NULL) {
		LOG_ERR("Unable to alloc video buffer");
		return -1;
	}

	LOG_INF("- capture buffer: %zu bytes at 0x%08x",
		bsize, (uint32_t)buf->buffer);

#if CONFIG_WAIT_ENTER_TO_CAPTURE
	console_getline_init();
#endif

	while (1) {
		/* Wait for the user to trigger a capture (text is ignored). */
#if CONFIG_WAIT_ENTER_TO_CAPTURE
		LOG_INF("Press Enter to capture a frame.");
		(void)console_getline();
#endif

		if (change_cpu_freq(true)) {
			continue;
		}

		ret = capture_one_jpeg(video, buf, bsize);
		if (ret) {
			LOG_WRN("Dropped bad capture (%d)", ret);
			change_cpu_freq(false);
			continue;
		}

		LOG_INF("JPEG at 0x%08x, size=%u bytes (dump 0x%08x ... 0x%08x)",
			(uint32_t)buf->buffer, buf->bytesused,
			(uint32_t)buf->buffer,
			(uint32_t)buf->buffer + buf->bytesused);

#ifdef CONFIG_VIDEO_MEMDUMP_HEX_CONSOLE
		dump_jpeg_hex(buf->buffer, buf->bytesused);
#else
		/* Enable for debugging */
		/*
		LOG_HEXDUMP_INF(&buf->buffer[buf->bytesused - 48], 48,
				"last 48 JPEG bytes");
		*/
#endif

		change_cpu_freq(false);
		k_sleep(K_SECONDS(1));
	}

	return 0;
}
