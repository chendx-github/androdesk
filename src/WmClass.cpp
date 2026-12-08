#include "WmClass.h"

#include <QByteArray>
#include <QDebug>
#include <QHash>

#include <unistd.h>

#include <X11/Xlib.h>
#include <X11/Xatom.h>

namespace ad {
namespace {

Display *dpy() {
    static Display *d = nullptr;
    if (!d) {
        d = XOpenDisplay(nullptr);
        if (!d) qWarning() << "WM_CLASS：打不开 X display，任务栏会把所有 guest 归成一类";
    }
    return d;
}

void writeClassString(Display *d, Window w, const QByteArray &name) {
    // WM_CLASS = 两个以 NUL 结尾的字符串（实例名、类名）
    QByteArray buf;
    buf.append(name).append('\0').append(name).append('\0');
    XChangeProperty(d, w, XA_WM_CLASS, XA_STRING, 8, PropModeReplace,
                    reinterpret_cast<const unsigned char *>(buf.constData()), buf.size());
}

// 每个 App 一个 1x1 的私有 leader 窗口（不映射），用作它所有窗口的 WM_CLIENT_LEADER。
// Muffin 要求 leader 的 WM_CLASS 与 _NET_WM_PID 跟窗口一致，所以两个属性都写。
Window leaderFor(Display *d, const QByteArray &name) {
    static QHash<QByteArray, Window> cache;
    auto it = cache.constFind(name);
    if (it != cache.constEnd()) return it.value();

    Window root = DefaultRootWindow(d);
    XSetWindowAttributes attr;
    attr.override_redirect = True;      // 不参与管理、不抢焦点
    attr.event_mask = 0;
    const Window w = XCreateWindow(d, root, -10, -10, 1, 1, 0, CopyFromParent, InputOutput,
                                   CopyFromParent, CWOverrideRedirect | CWEventMask, &attr);
    writeClassString(d, w, name);
    const long pid = long(getpid());
    XChangeProperty(d, w, XInternAtom(d, "_NET_WM_PID", False), XA_CARDINAL, 32,
                    PropModeReplace, reinterpret_cast<const unsigned char *>(&pid), 1);
    XFlush(d);
    cache.insert(name, w);
    return w;
}

} // namespace

void setWmClass(unsigned long winId, const QString &classId) {
    Display *d = dpy();
    if (!d || !winId) return;
    const QByteArray name = classId.toUtf8();
    const Window w = static_cast<Window>(winId);
    writeClassString(d, w, name);
    // 换上本 App 的 leader：对 get_app_from_window_group 这条判据是必要的
    // （Cinnamon 上仍会因 pid 相同而合并，见头注释）
    const Window leader = leaderFor(d, name);
    XChangeProperty(d, w, XInternAtom(d, "WM_CLIENT_LEADER", False), XA_WINDOW, 32,
                    PropModeReplace, reinterpret_cast<const unsigned char *>(&leader), 1);
    XFlush(d);
}

QString readWmClass(unsigned long winId) {
    Display *d = dpy();
    if (!d || !winId) return QStringLiteral("<空>");
    Atom type = None;
    int fmt = 0;
    unsigned long n = 0, after = 0;
    unsigned char *data = nullptr;
    QString out;
    if (XGetWindowProperty(d, static_cast<Window>(winId), XA_WM_CLASS, 0, 256, False, XA_STRING,
                           &type, &fmt, &n, &after, &data) == Success && data) {
        QStringList parts;
        int i = 0;
        while (i < int(n) && parts.size() < 2) {
            const char *p = reinterpret_cast<char *>(data) + i;
            const QByteArray one(p, int(qstrnlen(p, n - i)));
            parts << QString::fromUtf8(one);
            i += one.size() + 1;
        }
        out = parts.join(QLatin1Char('/'));
        XFree(data);
    }
    return out.isEmpty() ? QStringLiteral("<空>") : out;
}

} // namespace ad