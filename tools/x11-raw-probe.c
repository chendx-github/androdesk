/* 验证：不抢键的前提下能否旁听到 Super 与鼠标（XI2 raw events）。
   用途：Cinnamon 的开始菜单不是 X 窗口（合成器里的 actor），拿不到"窗口出现"事件，
   所以只能用设备级原始事件来判断"用户按了 Super / 点了面板菜单按钮"。 */
#include <stdio.h>
#include <string.h>
#include <X11/Xlib.h>
#include <X11/extensions/XInput2.h>

int main(void) {
    Display *dpy = XOpenDisplay(NULL);
    if (!dpy) { printf("打不开显示\n"); return 1; }
    int op = 0, ev = 0, ei = 0;
    if (!XQueryExtension(dpy, "XInputExtension", &op, &ev, &ei)) { printf("无 XInput 扩展\n"); return 1; }
    int major = 2, minor = 1;
    if (XIQueryVersion(dpy, &major, &minor) != Success) { printf("XI2 协商失败\n"); return 1; }
    printf("XI2 %d.%d ok\n", major, minor);

    int nkbd = 0;
    XIDeviceInfo *kbds = XIQueryDevice(dpy, XIAllDevices, &nkbd);
    int kbd = -1;
    for (int i = 0; i < nkbd; ++i)
        if (kbds[i].use == XISlaveKeyboard || strcmp(kbds[i].name, "Virtual core keyboard") == 0) {
            kbd = kbds[i].deviceid;
            printf("键盘设备 id=%d name=%s\n", kbd, kbds[i].name);
            break;
        }
    XIFreeDeviceInfo(kbds);
    if (kbd < 0) { printf("找不到键盘\n"); return 1; }

    unsigned char mask[XIMaskLen(XI_LASTEVENT)];
    memset(mask, 0, sizeof(mask));
    XISetMask(mask, XI_RawKeyPress);
    XISetMask(mask, XI_RawKeyRelease);
    XISetMask(mask, XI_RawButtonPress);
    XISetMask(mask, XI_RawButtonRelease);

    XIEventMask em;
    em.deviceid = kbd;
    em.mask_len = sizeof(mask);
    em.mask = mask;
    printf("XISelectEvents=%d\n", XISelectEvents(dpy, DefaultRootWindow(dpy), &em, 1));
    XSync(dpy, False);
    printf("开始旁听（按 Super / Esc / 点鼠标，Ctrl+C 退出）\n");
    fflush(stdout);

    XEvent xev;
    while (1) {
        XNextEvent(dpy, &xev);
        if (xev.type != GenericEvent) continue;
        XGenericEventCookie *cc = &xev.xcookie;
        if (cc->extension != op || !XGetEventData(dpy, cc)) continue;
        if (cc->evtype == XI_RawKeyPress || cc->evtype == XI_RawKeyRelease) {
            XIRawEvent *r = (XIRawEvent *)cc->data;
            printf("%s keycode=%d\n", cc->evtype == XI_RawKeyPress ? "KEY DOWN" : "KEY UP  ",
                   (int)r->detail);
            fflush(stdout);
        } else if (cc->evtype == XI_RawButtonPress || cc->evtype == XI_RawButtonRelease) {
            XIRawEvent *r = (XIRawEvent *)cc->data;
            printf("%s button=%d\n", cc->evtype == XI_RawButtonPress ? "BTN DOWN" : "BTN UP  ",
                   (int)r->detail);
            fflush(stdout);
        }
        XFreeEventData(dpy, cc);
    }
}
