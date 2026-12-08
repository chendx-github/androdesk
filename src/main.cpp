// androdesk —— 把 Android 设备上的 App 显示成 PC 上的**独立窗口**（USB/adb + H.264）。
//
// 形态：没有"桌面"，也不接管屏幕。每个 App 一个顶层窗口（自绘圆角/阴影/把手，
// 拖动缩放交给系统 WM），开始菜单是另一个独立窗口，任务栏用系统自己的。
#include "AdbBridge.h"
#include "LatencyStats.h"
#include "Shell.h"

#include <QApplication>
#include <QCommandLineParser>
#include <QFileInfo>
#include <QTimer>

#include <cstdio>

using namespace ad;

static void logHandler(QtMsgType type, const QMessageLogContext &, const QString &msg) {
    const char *tag = "I";
    switch (type) {
    case QtDebugMsg: tag = "D"; break;
    case QtInfoMsg: tag = "I"; break;
    case QtWarningMsg: tag = "W"; break;
    case QtCriticalMsg: tag = "E"; break;
    case QtFatalMsg: tag = "F"; break;
    }
    std::fprintf(stderr, "%s/androdesk: %s\n", tag, qUtf8Printable(msg));
    std::fflush(stderr);
}

int main(int argc, char **argv) {
    qInstallMessageHandler(logHandler);

    // Qt6 的 xcb 插件会从参数里读 -name/-class 来设 WM_CLASS；
    // 但 QCommandLineParser 会把它们当未知选项报错，所以先摘出来给 Qt，再给我们解析。
    // Qt6 的 xcb 插件会从原始 argv 里读 -name/-class 设 WM_CLASS（决定任务栏怎么分组），
    // 但 QCommandLineParser 会把它们当未知选项 —— 所以 argv 原样交给 Qt，过滤后再给自己解析。
    QStringList ourArgs;
    for (int i = 0; i < argc; ++i) ourArgs << QString::fromLocal8Bit(argv[i]);
    QString wmClass, wmName;
    for (int i = 1; i + 1 < ourArgs.size(); ++i) {
        const QString &flag = ourArgs[i];
        if (flag == QLatin1String("-class") || flag == QLatin1String("-name")) {
            if (flag == QLatin1String("-class")) wmClass = ourArgs[i + 1];
            else wmName = ourArgs[i + 1];
            ourArgs.removeAt(i);
            ourArgs.removeAt(i);
        }
    }
    QApplication app(argc, argv);
    // WM_CLASS 由 applicationName / desktopFileName 推导（Cinnamon 用它分组任务栏图标）：
    // 单进程时所有窗口同类 → 会被归到同一个图标下；每个 App 一个进程时用
    // `-class androdesk-<pkg>` 就能得到完全独立的任务栏图标。
    const QString appClass = wmClass.isEmpty() ? QStringLiteral("androdesk") : wmClass;
    QApplication::setApplicationName(appClass);
    QApplication::setApplicationDisplayName(QStringLiteral("androdesk"));
    QApplication::setApplicationVersion(QStringLiteral("0.2.0"));
    QApplication::setDesktopFileName(appClass);
    if (!wmName.isEmpty()) {
        // -name 只影响实例名（部分面板用它区分窗口）
        qInfo().noquote() << QStringLiteral("wm instance name=%1").arg(wmName);
    }
    qInfo().noquote() << QStringLiteral("wm class=%1").arg(appClass);

    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("Android apps as independent desktop windows over adb"));
    parser.addHelpOption();
    parser.addVersionOption();
    QCommandLineOption scaleOpt(QStringList{QStringLiteral("scale")},
                                QStringLiteral("UI 缩放（默认 1.4）"), QStringLiteral("scale"));
    QCommandLineOption devOpt(QStringList{QStringLiteral("dev")},
                              QStringLiteral("指定设备序列号（默认真机优先）"), QStringLiteral("serial"));
    // ---- 窗口子进程（一个 App 一个进程，任务栏才能一个 App 一个图标）----
    QCommandLineOption winRoleOpt(QStringList{QStringLiteral("window-role")},
                                  QStringLiteral("内部用：以“只承载一个 App 窗口”的子进程身份运行"));
    QCommandLineOption pkgWinOpt(QStringList{QStringLiteral("child-pkg")},
                                 QStringLiteral("内部用：子进程要承载的包名"),
                                 QStringLiteral("pkg"));
    QCommandLineOption actWinOpt(QStringList{QStringLiteral("child-act")},
                                 QStringLiteral("内部用：子进程要启动的 activity"),
                                 QStringLiteral("act"));
    QCommandLineOption labelWinOpt(QStringList{QStringLiteral("child-label")},
                                   QStringLiteral("内部用：App 显示名（任务栏 .desktop 的 Name）"),
                                   QStringLiteral("label"));
    QCommandLineOption userWinOpt(QStringList{QStringLiteral("child-user")},
                                  QStringLiteral("内部用：分身用户 id"), QStringLiteral("id"),
                                  QStringLiteral("0"));
    QCommandLineOption winIdOpt(QStringList{QStringLiteral("child-win")},
                                QStringLiteral("内部用：winId（服务端屏登记键，跨进程稳定）"),
                                QStringLiteral("id"));
    QCommandLineOption ctlPortOpt(QStringList{QStringLiteral("child-ctl")},
                                  QStringLiteral("内部用：控制通道本地端口"), QStringLiteral("port"));
    QCommandLineOption vidPortOpt(QStringList{QStringLiteral("child-vid")},
                                  QStringLiteral("内部用：视频通道本地端口"), QStringLiteral("port"));
    QCommandLineOption clipSetOpt(QStringList{QStringLiteral("clip-set")},
                                  QStringLiteral("调试：把这段文本写进设备剪贴板"), QStringLiteral("text"));
    QCommandLineOption unplugOpt(QStringList{QStringLiteral("dbg-unplug")},
                                 QStringLiteral("调试：模拟拔掉这台设备，格式 <serial>[@秒]"),
                                 QStringLiteral("spec"));
    QCommandLineOption clipGetOpt(QStringList{QStringLiteral("clip-get")},
                                  QStringLiteral("调试：3 秒后读一次设备剪贴板并打日志"));
    QCommandLineOption dbgCmdOpt(QStringList{QStringLiteral("dbg-cmd")},
                                 QStringLiteral("调试：给窗口子进程发命令，格式 pkg:cmd@秒"),
                                 QStringLiteral("spec"));
    QCommandLineOption pkgOpt(QStringList{QStringLiteral("pkg")},
                              QStringLiteral("启动就打开的 App（pkg[/activity]，none=不开）"),
                              QStringLiteral("pkg"));
    QCommandLineOption shotOpt(QStringList{QStringLiteral("shot-live")},
                              QStringLiteral("N 秒后把每个窗口各存一张 png 到 /tmp 并退出"),
                              QStringLiteral("seconds"));
    QCommandLineOption imeTestOpt(QStringList{QStringLiteral("ime-test")},
                              QStringLiteral("冒烟：合成输入法提交（可写 \"pinyin|中文\" 先组字再提交）"),
                              QStringLiteral("text"));
QCommandLineOption statsOpt(QStringList{QStringLiteral("stats")},
                             QStringLiteral("打印端到端延迟分段统计（每 2s 一行 stats ...）"));
QCommandLineOption suspendOpt(QStringList{QStringLiteral("suspend-cycle")},
                                  QStringLiteral("a,b 秒：挂起最近窗口 / 再恢复（挂起语义回归）"),
                                  QStringLiteral("a,b"));
    QCommandLineOption followFocusOpt(QStringList{QStringLiteral("follow-take-focus")},
                                      QStringLiteral("跟随弹出时抢走键盘焦点（会关掉系统菜单）"));
    QCommandLineOption agentOpt(QStringList{QStringLiteral("agent-start")},
                                QStringLiteral("启动 2s 后给每台设备重新下发手机端受控端（回归验证）"));
    QCommandLineOption noFollowOpt(QStringList{QStringLiteral("no-follow")},
                                   QStringLiteral("不跟随本机系统开始菜单（只用托盘/把手开菜单）"));
    QCommandLineOption followTestOpt(QStringList{QStringLiteral("follow-test")},
                                     QStringLiteral("N 秒后模拟一次系统菜单触发（回归验证）"),
                                     QStringLiteral("seconds"));
    QCommandLineOption openOpt(QStringList{QStringLiteral("open")},
                               QStringLiteral("N 秒后再开一个窗口，可重复：pkg[/act]@秒"),
                               QStringLiteral("pkg@seconds"));
    QCommandLineOption menuOpt(QStringList{QStringLiteral("menu-test")},
                              QStringLiteral("N 秒后在开始菜单里搜索并启动第一个匹配项"),
                              QStringLiteral("query@seconds"));
    // 设备屏幕：验证用（不想敲 Alt+O 时直接给参数），on|off
    QCommandLineOption screenOpt(QStringList{QStringLiteral("screen")},
                                 QStringLiteral("启动 3s 后灭/亮设备面板：on|off"),
                                 QStringLiteral("on|off"));
    parser.addOption(scaleOpt);
    parser.addOption(devOpt);
    parser.addOption(winRoleOpt);
    parser.addOption(pkgWinOpt);
    parser.addOption(actWinOpt);
    parser.addOption(labelWinOpt);
    parser.addOption(userWinOpt);
    parser.addOption(winIdOpt);
    parser.addOption(ctlPortOpt);
    parser.addOption(vidPortOpt);
    parser.addOption(clipSetOpt);
    parser.addOption(unplugOpt);
    parser.addOption(clipGetOpt);
    parser.addOption(dbgCmdOpt);
    parser.addOption(pkgOpt);
    parser.addOption(shotOpt);
    parser.addOption(menuOpt);
    parser.addOption(screenOpt);
    parser.addOption(openOpt);
    parser.addOption(agentOpt);
    parser.addOption(noFollowOpt);
    parser.addOption(followFocusOpt);
    parser.addOption(followTestOpt);
    parser.addOption(imeTestOpt);
parser.addOption(statsOpt);
parser.addOption(suspendOpt);
    parser.parse(ourArgs);

    // 延迟统计：命令行开关或环境变量（ANDRODESK_STATS=1）任一打开即可
if (parser.isSet(statsOpt) || ad::LatencyStats::enabledByEnv()) ad::st().setEnabled(true);
if (parser.isSet(scaleOpt)) qputenv("ANDRODESK_UI_SCALE", parser.value(scaleOpt).toUtf8());

    // ---- 窗口子进程：一个 App 一个进程 ----
    // 为什么要拆进程：Cinnamon 的 ShellWindowTracker 在 wm_class 找不到 .desktop 时会
    // 退到 pid / client-leader 分组 → 同进程的所有窗口必然被归成同一个 Shell.App，
    // 任务栏上就挤成一个图标。逐窗口换 WM_CLASS、换私有 leader 都试过无效（实测日志）。
    if (parser.isSet(winRoleOpt)) {
        AppEntry a;
        a.pkg = parser.value(pkgWinOpt);
        a.activity = parser.value(actWinOpt);
        a.userId = parser.value(userWinOpt).toInt();
        a.deviceSerial = parser.value(devOpt);
        a.label = parser.isSet(labelWinOpt) ? parser.value(labelWinOpt) : a.pkg;
        // 不 start()：子进程不拉 adb server、不轮询设备（那些是控制进程的事）
        AdbBridge adb;
        Shell shell(&adb, Shell::Role::WindowProcess);
        shell.startWindowProcess(a, parser.value(winIdOpt).toInt(),
                                 parser.value(ctlPortOpt).toInt(),
                                 parser.value(vidPortOpt).toInt());
        qInfo().noquote() << QStringLiteral("窗口子进程启动 pkg=%1 win=%2 serial=%3（pid=%4）")
                                     .arg(a.pkg, parser.value(winIdOpt),
                                          a.deviceSerial)
                                     .arg(qint64(QCoreApplication::applicationPid()));
        return app.exec();
    }

    AdbBridge adb;
    adb.start();
    Shell shell(&adb);
    if (parser.isSet(devOpt)) shell.setActiveDevice(parser.value(devOpt));
if (parser.isSet(imeTestOpt)) {
    const QString text = parser.value(imeTestOpt);
    QTimer::singleShot(2500, &shell, [&shell, text] { shell.debugImeInput(text); });
}
    if (parser.isSet(agentOpt)) {
        QTimer::singleShot(2000, &shell, [&shell] { shell.startDeviceAgent(); });
    }
    if (parser.isSet(noFollowOpt)) shell.setFollowSystemMenu(false);
    if (parser.isSet(followFocusOpt)) shell.setFollowTakeFocus(true);
    if (parser.isSet(followTestOpt)) {
        const int sec = qMax(1, parser.value(followTestOpt).toInt());
        QTimer::singleShot(sec * 1000, &shell, [&shell] { shell.debugTriggerFollow(); });
    }

    // 剪贴板调试入口（不依赖真实窗口，验证两条方向最快的方式）
    if (parser.isSet(clipSetOpt)) {
        const QString text = parser.value(clipSetOpt);
        QTimer::singleShot(3000, &shell, [&shell, text] { shell.debugClipSet(text); });
    }
    if (parser.isSet(unplugOpt)) {
        const QString spec = parser.value(unplugOpt);
        const int at = spec.lastIndexOf(QLatin1Char('@'));
        const QString serial = at > 0 ? spec.left(at) : spec;
        const int sec = at > 0 ? spec.mid(at + 1).toInt() : 6;
        QTimer::singleShot(qMax(0, sec) * 1000, &shell,
                           [&shell, serial] { shell.debugSimulateUnplug(serial); });
    }
    if (parser.isSet(clipGetOpt)) {
        QTimer::singleShot(3000, &shell, [&shell] { shell.debugClipGet(); });
    }

    // 调试：给窗口子进程定时发命令（验证"关窗→挂起→再开→复用同一块屏"）
    for (const QString &spec : parser.values(dbgCmdOpt)) {
        const int at = spec.lastIndexOf(QLatin1Char('@'));
        const int colon = spec.indexOf(QLatin1Char(':'));
        if (at <= 0 || colon <= 0) {
            qWarning().noquote() << QStringLiteral("--dbg-cmd 格式不对：%1").arg(spec);
            continue;
        }
        const QString pkg = spec.left(colon);
        const QString cmd = spec.mid(colon + 1, at - colon - 1);
        const int sec = qMax(0, spec.mid(at + 1).toInt());
        QTimer::singleShot(sec * 1000, &shell,
                           [&shell, pkg, cmd] { shell.debugChildCommand(pkg, cmd); });
    }

    // 回归验证：按时间表额外开窗（验证多窗口/任务栏分组/WM_CLASS 用）
    for (const QString &spec : parser.values(openOpt)) {
        const int at = spec.lastIndexOf(QLatin1Char('@'));
        if (at <= 0) {
            qWarning().noquote() << QStringLiteral("--open 格式不对：%1").arg(spec);
            continue;
        }
        const QString who = spec.left(at);
        const int sec = qMax(0, spec.mid(at + 1).toInt());
        QTimer::singleShot(sec * 1000, &shell, [&shell, who] {
            const int sl = who.indexOf(QLatin1Char('/'));
            // 序列号取"当前活跃设备"（自动探测完成后才知道），所以留到真正开窗时再取
            const QString serial = shell.activeDevice();
            if (sl > 0) shell.spawn(who.left(sl), who.mid(sl + 1), serial);
            else shell.spawn(who, QString(), serial);
        });
    }

    if (parser.isSet(screenOpt)) {
        const QString v = parser.value(screenOpt).trimmed().toLower();
        if (v == QLatin1String("on") || v == QLatin1String("off")) {
            QTimer::singleShot(3000, &shell,
                               [&shell, v] { shell.toggleDeviceScreen(v == QLatin1String("off")); });
            qInfo().noquote() << QStringLiteral("3s 后把设备屏幕置为 %1（--screen 调试）").arg(v);
        } else {
            qWarning().noquote() << QStringLiteral("--screen 只接受 on|off，收到：%1").arg(v);
        }
    }

    qInfo().noquote() << QStringLiteral(
            "快捷键：Alt+O 灭屏 · Alt+Shift+O 亮屏 · Alt+F 当前窗口全屏（与 scrcpy 一致）");

    if (parser.isSet(pkgOpt) && parser.value(pkgOpt) == QLatin1String("none")) {
        shell.setAutoSpawn(false);
        qInfo() << "自动启动应用与开机弹菜单已关闭（--pkg none）";
    }
    if (parser.isSet(pkgOpt) && parser.value(pkgOpt) != QLatin1String("none")) {
        const QString v = parser.value(pkgOpt);
        const int sl = v.indexOf('/');
        QTimer::singleShot(1500, &shell, [&shell, v, sl] {
            const QString pkg = sl > 0 ? v.left(sl) : v;
            const QString act = sl > 0 ? v.mid(sl + 1) : QStringLiteral(".Settings");
            shell.spawn(pkg, act, shell.activeDevice());
        });
    }

    if (parser.isSet(menuOpt)) {
        const QString v = parser.value(menuOpt);
        const int at = v.lastIndexOf('@');
        const QString q = at > 0 ? v.left(at) : v;
        const int sec = at > 0 ? v.mid(at + 1).toInt() : 5;
        QTimer::singleShot(sec * 1000, &shell, [&shell, q] {
            shell.toggleMenu("menu-test");
            QTimer::singleShot(300, &shell, [&shell, q] { shell.menuType(q); });
        });
    }

    if (parser.isSet(suspendOpt)) {
        const QStringList ab = parser.value(suspendOpt).split(',');
        if (ab.size() == 2) {
            QTimer::singleShot(100, &shell, [&shell, a = ab[0].toInt(), b = ab[1].toInt()] {
                shell.debugSuspendCycle(a, b);
            });
        }
    }

    if (parser.isSet(shotOpt)) {
        const int secs = qMax(1, parser.value(shotOpt).toInt());
        QTimer::singleShot(secs * 1000, &app, [&shell, &app] {
            const QStringList saved = shell.grabWindows(QStringLiteral("/tmp"));
            for (const QString &p : saved) {
                qInfo().noquote() << QStringLiteral("窗口截图已存 %1 (%2)")
                                         .arg(p, QFileInfo(p).exists() ? QStringLiteral("ok")
                                                                       : QStringLiteral("失败"));
            }
            qApp->quit();
        });
    }

    qInfo().noquote() << QStringLiteral("androdesk started (Qt %1, 独立窗口形态)").arg(QT_VERSION_STR);
    return QApplication::exec();
}
