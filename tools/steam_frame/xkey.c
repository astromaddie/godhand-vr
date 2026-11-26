/* Scripted keyboard input for unattended Frame runs (tools/steam_frame/frame.sh keys): XTest key events into the X
 * server the game's window is on (gamescope's Xwayland), so GHR sees them as its own keyboard.
 *
 *   xkey KEY[:MS] ...      tap each key (held MS milliseconds, default 120), 400 ms apart
 *   xkey wait:MS           pause
 *   xkey button1[:MS] ...  a mouse button (1 left, 2 middle, 3 right): GHR's square, R3 and triangle
 *
 * KEY is an X keysym name (Return, Up, Down, Left, Right, space, Escape, j, k...). Built by tools/steam_frame/build.sh
 * for the Frame; it opens libX11 and libXtst there. */
#include <X11/Xlib.h>
#include <X11/extensions/XTest.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void sleep_ms(long ms)
{
    struct timespec t = {ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&t, NULL);
}

int main(int argc, char **argv)
{
    Display *display = XOpenDisplay(NULL);
    if (!display)
    {
        fprintf(stderr, "xkey: can't open display %s\n", getenv("DISPLAY") ? getenv("DISPLAY") : "(unset)");
        return 1;
    }
    int event, error, major, minor;
    if (!XTestQueryExtension(display, &event, &error, &major, &minor))
    {
        fprintf(stderr, "xkey: no XTest on this display\n");
        return 1;
    }
    for (int i = 1; i < argc; ++i)
    {
        char name[64];
        long ms = 120;
        snprintf(name, sizeof name, "%s", argv[i]);
        char *colon = strchr(name, ':');
        if (colon)
        {
            *colon = 0;
            ms = strtol(colon + 1, NULL, 10);
        }
        if (strcmp(name, "wait") == 0)
        {
            sleep_ms(ms);
            continue;
        }
        if (strncmp(name, "button", 6) == 0 && name[6] >= '1' && name[6] <= '3' && !name[7])
        {
            const unsigned button = (unsigned)(name[6] - '0');
            XTestFakeButtonEvent(display, button, True, 0);
            XFlush(display);
            sleep_ms(ms);
            XTestFakeButtonEvent(display, button, False, 0);
            XFlush(display);
            printf("xkey: %s %ld ms\n", name, ms);
            fflush(stdout);
            sleep_ms(400);
            continue;
        }
        KeySym sym = XStringToKeysym(name);
        KeyCode code = sym == NoSymbol ? 0 : XKeysymToKeycode(display, sym);
        if (!code)
        {
            fprintf(stderr, "xkey: unknown key %s\n", name);
            return 2;
        }
        XTestFakeKeyEvent(display, code, True, 0);
        XFlush(display);
        sleep_ms(ms);
        XTestFakeKeyEvent(display, code, False, 0);
        XFlush(display);
        printf("xkey: %s %ld ms\n", name, ms);
        fflush(stdout);
        sleep_ms(400);
    }
    XCloseDisplay(display);
    return 0;
}
