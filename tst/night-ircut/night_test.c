#include "check.h"
#include "night.h"

volatile char keepRunning = 1;
struct AppConfig app_config;

void *night_thread(void);

static char calls[128];
static int failPin = -1;

int gpio_init(void) { return EXIT_SUCCESS; }
void gpio_deinit(void) {}
int gpio_read(char pin, bool *value) { return EXIT_FAILURE; }
int gpio_write(char pin, bool value) {
    sprintf(calls + strlen(calls), "%d=%d ", pin, value);
    return pin == failPin ? EXIT_FAILURE : EXIT_SUCCESS;
}
void set_grayscale(bool active) {}

int __wrap_usleep(useconds_t usec) {
    sprintf(calls + strlen(calls), "wait%d ", (int)usec);
    return 0;
}

static void setup(int pin1, int pin2, int enable) {
    app_config.ir_cut_pin1 = pin1;
    app_config.ir_cut_pin2 = pin2;
    app_config.ir_cut_enable_pin = enable;
    app_config.ir_led_pin = app_config.ir_sensor_pin = 999;
    app_config.pin_switch_delay_us = 1000;
}

static const char *move(bool day) {
    calls[0] = 0;
    night_ircut(day);
    return calls;
}

int main(void) {
    /* One pin per direction: both end up low */
    setup(1, 2, 999);
    CHECK(!strcmp(move(true), "1=0 2=1 wait100000 1=0 2=0 "));
    CHECK(!strcmp(move(false), "1=1 2=0 wait100000 1=0 2=0 "));

    /* Direction and enable: the direction keeps its level */
    setup(20, 999, 6);
    CHECK(!strcmp(move(true), "20=0 6=1 wait100000 6=0 "));
    CHECK(night_ircut_on());
    CHECK(!strcmp(move(false), "20=1 6=1 wait100000 6=0 "));
    CHECK(!night_ircut_on());

    /* The other polarity */
    setup(999, 20, 6);
    CHECK(!strcmp(move(true), "20=1 6=1 wait100000 6=0 "));

    /* No pulse without the direction */
    setup(20, 999, 6);
    failPin = 20;
    CHECK(!strcmp(move(false), "20=1 "));
    CHECK(night_ircut_on());
    failPin = -1;

    /* The enable pin goes low before anything else at start */
    calls[0] = 0;
    keepRunning = 0;
    night_thread();
    CHECK(!strncmp(calls, "6=0 ", 4));

    CHECK_DONE();
}
