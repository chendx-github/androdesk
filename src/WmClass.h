// WmClass —— 决定 Cinnamon 面板怎么把窗口分组（"每个 App 一个任务栏图标"）。
//
// 为什么要单独一个编译单元：Xlib 把 `None` 定义成 0 号宏，而 GuestWindow 里到处是
// `Edge::None` 这类枚举 —— 在那里 include Xlib 直接编译不过。所以 X11 代码关在这里，
// 对外只暴露不依赖 X 类型的函数。
//
// 两个要点（都是实测踩出来的）：
//
// 1) WM_CLASS 必须在窗口 **map 之前**写好。Qt 只在创建原生窗口那一刻按
//    QApplication::applicationName 写一次，所以单进程里所有 guest 窗口默认同名，
//    面板自然把它们归成一个图标。
//
// 2) 但**对 Cinnamon 而言 WM_CLASS 不足以分组**（实测结论，别被直觉骗了）：
//    ShellWindowTracker 在 wm_class 找不到对应 .desktop 文件时会退到
//        get_app_from_window_wmclass → get_app_from_window_pid → get_app_from_window_group
//    同进程的所有窗口都共享一个 pid，于是即便 WM_CLASS 各不相同、连 WM_CLIENT_LEADER
//    都换成了每个 App 一个私有隐藏窗口（下面这么做了），Cinnamon 依然把两个 guest
//    判成同一个 Shell.App（实测 `window:5630|n=2|name=androdesk-com.android.browser`）。
//    真正的独立任务栏图标只能靠"每个 App 一个进程"（那时 Qt 的 `-class` 天然生效，已验证）。
//
//    既然已经写了就不白写：按 WM_CLASS 分组的其它面板（XFCE/KDE 系）会因此得到
//    每个 App 独立的按钮；同一 App 的多个窗口也仍然共用一个 leader（= 一组）。
#pragma once

#include <QString>

namespace ad {

// winId 是 Qt 的 WId（X11 下就是 Window/XID）。
// classId 同时用作实例名和类名，也是 leader 的分组键：同一个 classId 的窗口共用一个 leader。
void setWmClass(unsigned long winId, const QString &classId);

QString readWmClass(unsigned long winId);   // 调试：把当前 WM_CLASS 读成 "实例/类"

} // namespace ad