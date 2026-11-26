/* Scripted controller input for unattended Frame runs (tools/steam_frame/frame.sh pad): a virtual Xbox-layout
 * gamepad through /dev/uinput, so GHR reads it with SDL like any USB controller. The device exists only while vpad
 * runs. Its USB ids are pid.codes' test ids (1209:0001), not a real pad's: Steam lists the controllers it takes over
 * (Xbox, PlayStation...) in SDL_GAMECONTROLLER_IGNORE_DEVICES for the games it launches, and SDL builds a mapping for
 * an unknown evdev pad with the standard buttons and axes.
 *
 *   vpad STEP ...
 *     wait:MS            pause
 *     BUTTON[:MS]        tap a button (held MS, default 120), then 400 ms: a b x y lb rb back start guide ls rs
 *     STICK:DIR:MS       hold a stick (lx or rx) to up / down / left / right for MS
 *
 * It waits 2 s after creating the device so the game sees it before the first step. The steamos user is in the
 * input group, which can write /dev/uinput on SteamOS. */
#include <fcntl.h>
#include <linux/uinput.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int fd = -1;

static void sleep_ms(long ms)
{
    struct timespec t = {ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&t, NULL);
}

static void emit(int type, int code, int value)
{
    struct input_event e;
    memset(&e, 0, sizeof e);
    e.type = type;
    e.code = code;
    e.value = value;
    if (write(fd, &e, sizeof e) != (ssize_t)sizeof e)
        perror("vpad: write");
}

static void sync_events(void) { emit(EV_SYN, SYN_REPORT, 0); }

static const struct { const char *name; int code; } buttons[] = {
    {"a", BTN_SOUTH}, {"b", BTN_EAST}, {"x", BTN_WEST}, {"y", BTN_NORTH}, {"lb", BTN_TL}, {"rb", BTN_TR},
    {"back", BTN_SELECT}, {"start", BTN_START}, {"guide", BTN_MODE}, {"ls", BTN_THUMBL}, {"rs", BTN_THUMBR},
};

static void axis_setup(int code, int min, int max)
{
    struct uinput_abs_setup abs;
    memset(&abs, 0, sizeof abs);
    abs.code = code;
    abs.absinfo.minimum = min;
    abs.absinfo.maximum = max;
    if (code == ABS_X || code == ABS_Y || code == ABS_RX || code == ABS_RY)
    {
        abs.absinfo.fuzz = 16;
        abs.absinfo.flat = 128;
    }
    ioctl(fd, UI_SET_ABSBIT, code);
    ioctl(fd, UI_ABS_SETUP, &abs);
}

int main(int argc, char **argv)
{
    fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK);
    if (fd < 0)
    {
        perror("vpad: /dev/uinput");
        return 1;
    }
    ioctl(fd, UI_SET_EVBIT, EV_KEY);
    ioctl(fd, UI_SET_EVBIT, EV_ABS);
    for (size_t i = 0; i < sizeof buttons / sizeof buttons[0]; ++i)
        ioctl(fd, UI_SET_KEYBIT, buttons[i].code);
    axis_setup(ABS_X, -32768, 32767);
    axis_setup(ABS_Y, -32768, 32767);
    axis_setup(ABS_RX, -32768, 32767);
    axis_setup(ABS_RY, -32768, 32767);
    axis_setup(ABS_Z, 0, 255);
    axis_setup(ABS_RZ, 0, 255);
    axis_setup(ABS_HAT0X, -1, 1);
    axis_setup(ABS_HAT0Y, -1, 1);
    struct uinput_setup setup;
    memset(&setup, 0, sizeof setup);
    setup.id.bustype = BUS_USB;
    setup.id.vendor = 0x1209;
    setup.id.product = 0x0001;
    setup.id.version = 0x0001;
    snprintf(setup.name, UINPUT_MAX_NAME_SIZE, "GHR test pad (vpad)");
    if (ioctl(fd, UI_DEV_SETUP, &setup) < 0 || ioctl(fd, UI_DEV_CREATE) < 0)
    {
        perror("vpad: create");
        return 1;
    }
    sleep_ms(2000);
    for (int i = 1; i < argc; ++i)
    {
        char step[64];
        snprintf(step, sizeof step, "%s", argv[i]);
        char *a = strtok(step, ":"), *b = strtok(NULL, ":"), *c = strtok(NULL, ":");
        if (strcmp(a, "wait") == 0)
        {
            sleep_ms(b ? strtol(b, NULL, 10) : 1000);
            continue;
        }
        if (strcmp(a, "lx") == 0 || strcmp(a, "rx") == 0)
        {
            const int right = strcmp(a, "rx") == 0;
            const int x = right ? ABS_RX : ABS_X, y = right ? ABS_RY : ABS_Y;
            const int axis = b && (strcmp(b, "left") == 0 || strcmp(b, "right") == 0) ? x : y;
            const int value = b && (strcmp(b, "left") == 0 || strcmp(b, "up") == 0) ? -32767 : 32767;
            emit(EV_ABS, axis, value);
            sync_events();
            sleep_ms(c ? strtol(c, NULL, 10) : 500);
            emit(EV_ABS, axis, 0);
            sync_events();
            printf("vpad: %s %s\n", a, b ? b : "?");
            fflush(stdout);
            sleep_ms(200);
            continue;
        }
        int code = -1;
        for (size_t k = 0; k < sizeof buttons / sizeof buttons[0]; ++k)
            if (strcmp(a, buttons[k].name) == 0)
                code = buttons[k].code;
        if (code < 0)
        {
            fprintf(stderr, "vpad: unknown step %s\n", argv[i]);
            break;
        }
        emit(EV_KEY, code, 1);
        sync_events();
        sleep_ms(b ? strtol(b, NULL, 10) : 120);
        emit(EV_KEY, code, 0);
        sync_events();
        printf("vpad: %s\n", a);
        fflush(stdout);
        sleep_ms(400);
    }
    sleep_ms(500);
    ioctl(fd, UI_DEV_DESTROY);
    close(fd);
    return 0;
}
