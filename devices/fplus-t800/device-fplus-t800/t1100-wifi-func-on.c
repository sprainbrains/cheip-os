// Trigger WMT WIFI function-on through /dev/stpwmt so wlan_drv_gen3 runs
// wlanProbe and creates wlan0.  The T800 WMT driver accepts a magic-tagged
// argument (0xBEEF0000 | WMTDRV_TYPE_WIFI) for _IOW(0xa0, 6, int).
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define WMT_IOCTL_FUNC_ON 0x4004a006UL
#define WMTDRV_TYPE_WIFI 3
#define WMT_ARG_ON (0xBEEF0000UL | WMTDRV_TYPE_WIFI)

int main(void)
{
	int fd = open("/dev/stpwmt", O_RDWR);

	if (fd < 0) {
		fprintf(stderr, "open /dev/stpwmt: %s\n", strerror(errno));
		return 1;
	}
	if (ioctl(fd, WMT_IOCTL_FUNC_ON, WMT_ARG_ON) < 0) {
		fprintf(stderr, "ioctl WMT func-on: %s\n", strerror(errno));
		close(fd);
		return 2;
	}
	close(fd);
	return 0;
}
