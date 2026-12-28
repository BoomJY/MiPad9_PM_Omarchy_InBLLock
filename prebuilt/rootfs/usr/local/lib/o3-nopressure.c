// o3-nopressure.so — make libinput treat the floating keyboard's touchpad as a pressure pad.
//
// "Xiaomi Touch" is re-emitted by Android through uhid (BUS_VIRTUAL), so libinput does not apply
// device quirks to it, and this kernel (6.18-android17) rejects the uinput capability ioctls and
// ignores EVIOCSABS, so the axes cannot be fixed from outside the compositor either. Its
// ABS_MT_PRESSURE axis is declared 0..65535 but only reports ~17..40 for a finger, so libinput's
// default thresholds (>= 7864 counts as a touch) never fire and every touch stays "hovering": the
// cursor never moves. libinput disables the pressure axes when they carry a resolution (its
// PressurePad handling), so this preload reports one for that single ioctl on that single device.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdarg.h>
#include <string.h>
#include <sys/ioctl.h>
#include <linux/input.h>

#define DEVICE_NAME "Xiaomi Touch"

int ioctl(int fd, unsigned long request, ...)
{
    static int (*real_ioctl)(int, unsigned long, ...);
    void *arg;
    va_list ap;

    if (!real_ioctl)
        real_ioctl = dlsym(RTLD_NEXT, "ioctl");
    va_start(ap, request);
    arg = va_arg(ap, void *);
    va_end(ap);

    int rc = real_ioctl(fd, request, arg);
    if (rc == 0 && arg && request == EVIOCGABS(ABS_MT_PRESSURE)) {
        char name[sizeof(DEVICE_NAME)] = {0};
        if (real_ioctl(fd, EVIOCGNAME(sizeof(name)), name) >= 0 && strcmp(name, DEVICE_NAME) == 0)
            ((struct input_absinfo *)arg)->resolution = 1;
    }
    return rc;
}
