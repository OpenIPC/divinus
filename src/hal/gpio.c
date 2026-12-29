#include "gpio.h"

#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 8, 0)
int fd_gpio = 0;

char gpio_count = 0;

void gpio_deinit(void) {
    if (!fd_gpio) return;
    close(fd_gpio);
    fd_gpio = 0;
}

int gpio_init(void) {
    const char *paths[] = {"/dev/gpiochip0", "/sys/class/gpio/gpiochip0", NULL};
    const char **path = paths;
    while (*path) {
        if (access(*path++, F_OK)) continue;
        if ((fd_gpio = open(*(path - 1), O_RDWR)) < 0)
            HAL_ERROR("gpio", "Unable to open the device %s!\n", *(path - 1));
        else break;
    }

    if (!fd_gpio) return EXIT_FAILURE;

    struct gpiochip_info info;
    int ret = ioctl(fd_gpio, GPIO_GET_CHIPINFO_IOCTL, &info);
    if (ret == -1) {
        gpio_deinit();
        HAL_ERROR("gpio", "Unable to enumerate the GPIO lines!\n");
    } else gpio_count = info.lines;

    return EXIT_SUCCESS;
}

#ifdef GPIO_V2_GET_LINE_IOCTL
/* Version 2 of the interface came with Linux 5.10, and newer kernels can be
 * built without version 1. A kernel that lacks one of them answers EINVAL. */
static int gpio_request_v2(char pin, bool output, bool value) {
    struct gpio_v2_line_request req = { .offsets[0] = pin, .num_lines = 1,
        .consumer = "divinus",
        .config.flags = output ? GPIO_V2_LINE_FLAG_OUTPUT : GPIO_V2_LINE_FLAG_INPUT };

    if (output) {
        req.config.num_attrs = 1;
        req.config.attrs[0].mask = 1;
        req.config.attrs[0].attr.id = GPIO_V2_LINE_ATTR_ID_OUTPUT_VALUES;
        req.config.attrs[0].attr.values = value;
    }

    return ioctl(fd_gpio, GPIO_V2_GET_LINE_IOCTL, &req) == -1 ? -1 : req.fd;
}
#endif

int gpio_read(char pin, bool *value) {
#ifdef GPIO_V2_GET_LINE_IOCTL
    int fd = gpio_request_v2(pin, false, false);
    if (fd >= 0) {
        struct gpio_v2_line_values line = { .mask = 1 };
        int err = ioctl(fd, GPIO_V2_LINE_GET_VALUES_IOCTL, &line) == -1 ? errno : 0;
        close(fd);
        if (err)
            HAL_ERROR("gpio", "Unable to read the value of GPIO pin %d (error #%d)!\n", pin, err);
        *value = line.bits & 1;
        return EXIT_SUCCESS;
    }
    if (errno != EINVAL)
        HAL_ERROR("gpio", "Unable to request a read on GPIO pin %d (error #%d)!\n", pin, errno);
#endif

    struct gpiohandle_request req = { .lineoffsets[0] = pin, .lines = 1, 
        .flags = GPIOHANDLE_REQUEST_INPUT };

    int ret = ioctl(fd_gpio, GPIO_GET_LINEHANDLE_IOCTL, &req);
    if (ret == -1)
        HAL_ERROR("gpio", "Unable to request a read on GPIO pin %d (error #%d)!\n", pin, errno);

    struct gpiohandle_data data;
    ret = ioctl(req.fd, GPIOHANDLE_GET_LINE_VALUES_IOCTL, &data);
    if (ret == -1) {
        close(req.fd);
        HAL_ERROR("gpio", "Unable to read the value of GPIO pin %d (error #%d)!\n", pin, errno);
    }

    *value = data.values[0];
    close(req.fd);
    return EXIT_SUCCESS;
}

int gpio_write(char pin, bool value) {
#ifdef GPIO_V2_GET_LINE_IOCTL
    int fd = gpio_request_v2(pin, true, value);
    if (fd >= 0) {
        close(fd);
        return EXIT_SUCCESS;
    }
    if (errno != EINVAL)
        HAL_ERROR("gpio", "Unable to request a write on GPIO pin %d (error #%d)!\n", pin, errno);
#endif

    struct gpiohandle_request req = { .default_values[0] = value, .lineoffsets[0] = pin,
        .lines = 1, .flags = GPIOHANDLE_REQUEST_OUTPUT };

    int ret = ioctl(fd_gpio, GPIO_GET_LINEHANDLE_IOCTL, &req);
    if (ret == -1)
        HAL_ERROR("gpio", "Unable to request a write on GPIO pin %d (error #%d)!\n", pin, errno);

    close(req.fd);

    return EXIT_SUCCESS;
}
#else
void gpio_deinit(void) {}

int gpio_init(void) {
    return EXIT_SUCCESS;
}

/* The exported line's sysfs directory is "gpio<n>" on most kernels but
 * "GPIO<n>" on Fullhan kernels; probe both and cache the format. */
static const char *gpio_node(char pin) {
    static char fmt[24];
    static char dir[40];
    if (!fmt[0]) {
        char probe[40];
        sprintf(probe, "/sys/class/gpio/GPIO%d", pin);
        strcpy(fmt, access(probe, F_OK) == 0 ?
            "/sys/class/gpio/GPIO%d" : "/sys/class/gpio/gpio%d");
    }
    sprintf(dir, fmt, pin);
    return dir;
}

static inline int gpio_direction(char pin, char *mode) {
    char path[48];
    sprintf(path, "%s/direction", gpio_node(pin));
    int fd = open(path, O_WRONLY);
    if (fd < 0)
        HAL_ERROR("gpio", "Unable to control the direction of GPIO pin %d!\n", pin);
    if (write(fd, mode, strlen(mode)) < 0) {
        close(fd);
        HAL_ERROR("gpio", "Unable to set the direction of GPIO pin %d!\n", pin);
    }

    close(fd);
    return EXIT_SUCCESS;
}

static inline int gpio_export(char pin, bool create) {
    char path[40];
    int fd = open(create ? "/sys/class/gpio/export" :
       "/sys/class/gpio/unexport", O_WRONLY);
    if (fd < 0)
        HAL_ERROR("gpio", "Unable to (un)export a GPIO pin!\n");

    char val[4];
    sprintf(val, "%d", pin);
    if (write(fd, val, strlen(val)) < 0) {
        close(fd);
        HAL_ERROR("gpio", "Unable to %s GPIO pin %d!\n", 
            create ? "export" : "unexport", pin);
    }

    close(fd);
    return EXIT_SUCCESS;
}

int gpio_read(char pin, bool *value) {
    gpio_export(pin, true);
    if (gpio_direction(pin, "in")) return EXIT_FAILURE;

    char path[48];
    sprintf(path, "%s/value", gpio_node(pin));
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        HAL_ERROR("gpio", "Unable to read from GPIO pin %d!\n", pin);

    char val = 0;
    lseek(fd, 0, SEEK_SET);
    read(fd, &val, 1);
    if (!val) {
        close(fd);
        HAL_ERROR("gpio", "Unable to read from GPIO pin %d!\n", pin);
    }
    *value = val - 0x30;
    close(fd);

    /* An input line must stay an input: switching it to output would drive it */
    if (gpio_export(pin, false)) return EXIT_FAILURE;

    return EXIT_SUCCESS;
}

int gpio_write(char pin, bool value) {
    gpio_export(pin, true);
    if (gpio_direction(pin, "out")) return EXIT_FAILURE;

    char path[48];
    sprintf(path, "%s/value", gpio_node(pin));
    int fd = open(path, O_WRONLY);
    if (fd < 0)
        HAL_ERROR("gpio", "Unable to write to GPIO pin %d!\n", pin);

    char val = value ? '1' : '0';
    if (write(fd, &val, 1) < 0) {
        close(fd);
        HAL_ERROR("gpio", "Unable to write to GPIO pin %d!\n", pin);
    }
    close(fd);

    if (gpio_export(pin, false)) return EXIT_FAILURE;

    return EXIT_SUCCESS;
}
#endif