/* Interactive integration fixture; run on WayDisplay's X11 display.
 * Use actual remote client input, not XSendEvent/XTest, for this test. */
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static Display* display;
static Window   root, owner, other, menu, submenu;
static GC       gc;
static unsigned completed;
static bool     pressed_submenu;
static bool     menu_moved;

static unsigned long color(const char* name) {
    XColor screen, exact;
    if (!XAllocNamedColor(display, DefaultColormap(display, DefaultScreen(display)), name, &screen, &exact))
    {
        fprintf(stderr, "Cannot allocate %s\n", name);
        exit(1);
    }
    return screen.pixel;
}

static Window make_window(int x, int y, unsigned width, unsigned height, const char* title, const char* background, Window parent) {
    XSetWindowAttributes attrs = {0};
    attrs.background_pixel     = color(background);
    attrs.override_redirect    = parent != None;
    attrs.event_mask           = ExposureMask | ButtonPressMask | ButtonReleaseMask | FocusChangeMask | StructureNotifyMask;
    Window win                 = XCreateWindow(display, root, x, y, width, height, 0, CopyFromParent, InputOutput, CopyFromParent,
                                               CWBackPixel | CWOverrideRedirect | CWEventMask, &attrs);
    XStoreName(display, win, title);
    if (parent != None)
    {
        Atom type     = XInternAtom(display, "_NET_WM_WINDOW_TYPE_POPUP_MENU", False);
        Atom property = XInternAtom(display, "_NET_WM_WINDOW_TYPE", False);
        XChangeProperty(display, win, property, XA_ATOM, 32, PropModeReplace, (unsigned char*)&type, 1);
        XSetTransientForHint(display, win, parent);
    }
    XMapWindow(display, win);
    return win;
}

static void root_origin(Window win, int* x, int* y) {
    Window child;
    if (!XTranslateCoordinates(display, win, root, 0, 0, x, y, &child))
    {
        fprintf(stderr, "Cannot translate popup origin\n");
        exit(1);
    }
}

static void draw(Window win, const char* line1, const char* line2) {
    XDrawString(display, win, gc, 10, 24, line1, (int)strlen(line1));
    XDrawString(display, win, gc, 10, 44, line2, (int)strlen(line2));
}

static void close_popups(void) {
    if (submenu != None)
    {
        XDestroyWindow(display, submenu);
        submenu = None;
    }
    if (menu != None)
    {
        XDestroyWindow(display, menu);
        menu = None;
    }
    pressed_submenu = false;
    menu_moved      = false;
}

static void release(Window win) {
    int x, y;
    if (win == owner && menu == None)
    {
        root_origin(owner, &x, &y);
        menu = make_window(x + 25, y + 65, 225, 75, "Popup", "#f3cb67", owner);
        puts("POPUP mapped: click it to move it and open a nested submenu");
    }
    else if (win == menu && !menu_moved)
    {
        root_origin(owner, &x, &y);
        XMoveWindow(display, menu, x + 55, y + 90);
        submenu    = make_window(x + 170, y + 110, 210, 80, "Nested popup", "#a6e9ad", menu);
        menu_moved = true;
        puts("POPUP moved; nested submenu mapped (overlaps popup)");
    }
    else if (win == submenu)
    {
        Window focused;
        int    revert;
        XGetInputFocus(display, &focused, &revert);
        if (!pressed_submenu || focused != owner)
        {
            fprintf(stderr, "FAIL: nested popup press/release or owner focus (focus=0x%lx owner=0x%lx)\n", focused, owner);
            close_popups();
            XCloseDisplay(display);
            exit(1);
        }
        close_popups();
        printf("PASS cycle %u: nested popup press/release, owner focus, popup destruction\n", ++completed);
    }
    XFlush(display);
}

int main(int argc, char** argv) {
    bool check_software = argc == 2 && strcmp(argv[1], "--check-software") == 0;
    bool stress = argc == 2 && strcmp(argv[1], "--stress") == 0;
    if (argc != 1 && !check_software && !stress)
    {
        fprintf(stderr, "Usage: %s [--check-software | --stress]\n", argv[0]);
        return 2;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    display = XOpenDisplay(NULL);
    if (!display)
    {
        fprintf(stderr, "Cannot open DISPLAY\n");
        return 1;
    }
    int  opcode, event, error;
    bool dri3 = XQueryExtension(display, "DRI3", &opcode, &event, &error);
    printf("DISPLAY=%s vendor=%s release=%d DRI3=%s\n", DisplayString(display), ServerVendor(display), VendorRelease(display),
           dri3 ? "present" : "absent");
    if (check_software)
    {
        puts(dri3 ? "FAIL: DRI3 advertised despite expected software mode"
                  : "PASS: DRI3 not advertised (does not independently prove glamor is disabled)");
        XCloseDisplay(display);
        return dri3 ? 1 : 0;
    }
    root = DefaultRootWindow(display);
    if (stress)
    {
        for (unsigned i = 0; i < 100; ++i)
        {
            Window win = make_window(20, 20, 160, 120, "WayDisplay lifecycle", "white", None);
            XEvent event;
            do {
                XWindowEvent(display, win, StructureNotifyMask, &event);
            } while (event.type != MapNotify);
            XMoveResizeWindow(display, win, 40, 40, 200, 140);
            XSetInputFocus(display, win, RevertToPointerRoot, CurrentTime);
            XDestroyWindow(display, win);
            XSync(display, False);
        }
        puts("PASS 100 map/move/resize/focus/destroy cycles");
        XCloseDisplay(display);
        return 0;
    }
    gc   = XCreateGC(display, root, 0, NULL);
    XSetForeground(display, gc, BlackPixel(display, DefaultScreen(display)));
    owner = make_window(40, 60, 410, 250, "WayDisplay popup owner", "#e7efff", None);
    other = make_window(490, 60, 270, 150, "WayDisplay focus target", "#f0d8ea", None);
    puts("Click owner, popup, then nested submenu. Repeat after clicking the other window.");
    puts("Also switch focus with both popups open, refocus owner and click nested submenu.");
    puts("Exit using Ctrl+C in the launching terminal.");
    for (;;)
    {
        XEvent e;
        XNextEvent(display, &e);
        Window win = e.xany.window;
        if (e.type == Expose && e.xexpose.count == 0)
        {
            if (win == owner)
                draw(win, "Popup owner: click to open", "Refocus here before submenu selection");
            else if (win == other)
                draw(win, "Click to change focus", "Then click the owner again");
            else if (win == menu)
                draw(win, "Click to open submenu", "Amber menu");
            else if (win == submenu)
                draw(win, "Click to complete cycle", "Green submenu");
        }
        else if (e.type == ButtonPress && e.xbutton.button == Button1)
        {
            if (win == submenu)
                pressed_submenu = true;
            printf("press window=0x%lx at %d,%d\n", win, e.xbutton.x, e.xbutton.y);
        }
        else if (e.type == ButtonRelease && e.xbutton.button == Button1)
        {
            printf("release window=0x%lx at %d,%d\n", win, e.xbutton.x, e.xbutton.y);
            release(win);
        }
        else if (e.type == FocusIn || e.type == FocusOut)
        {
            printf("%s window=0x%lx\n", e.type == FocusIn ? "focus-in" : "focus-out", win);
        }
    }
}
