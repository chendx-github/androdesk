// AdbBridge —— 与 Android 设备的唯一通道（替代 MacDesk 的 ShizukuBridge + GuestServerProcess）。
//
// 关键事实：`adb shell` 连上设备后的身份就是 **shell / uid 2000**，与 Shizuku 在设备上提供的
// 身份完全等价（ADD_TRUSTED_DISPLAY / INJECT_EVENTS / CAPTURE_AUDIO_OUTPUT 都在组权限里）。
// 所以桌面端只需要 adb 本身，不需要 root、不需要 priv-app、不需要设备端常驻前台 App。
//
// 线程模型：
//   · 所有 adb 调用都在后台线程执行（同步 waitForFinished），避免卡住 UI —— MacDesk 曾在
//     onTouchEvent 里同步跑 shell 命令，直接被判 Input dispatching timed out 而 ANR。
//   · UI 线程只通过信号拿到结果。
#pragma once

#include <QMetaType>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVector>

#include <functional>

namespace ad {

struct DeviceInfo {
    QString serial;
    QString state;      // device / offline / unauthorized
    QString product;
    QString model;
    QString device;
    QString transportId;
    bool online() const { return state == QLatin1String("device"); }
};

struct AdbResult {
    bool ok = false;
    int code = -1;
    QString out;        // stdout + stderr（合并，便于看报错）
    QString error;      // 启动失败原因（adb 不存在等）
};

class AdbBridge : public QObject {
    Q_OBJECT
public:
    explicit AdbBridge(QObject *parent = nullptr);
    ~AdbBridge() override;

    static QString adbPath();

    // 在**后台线程**执行一次 adb（阻塞）。UI 线程请用 asyncShell/asyncRun。
    static AdbResult runBlocking(const QStringList &args, int timeoutMs = 8000);

    void start();       // 起设备轮询
    void stop();
    // 手动刷新：立刻跑一次 `adb devices -l`（不等 2s 的轮询周期）。
    // 插拔设备时轮询一般能在 2s 内反映出来，但用户点"刷新"要的是立刻。
    void refreshDevicesNow();

    // 异步：结果回到 UI 线程
    void asyncShell(const QString &serial, const QString &cmd,
                    std::function<void(const AdbResult &)> cb);
    void asyncRun(const QStringList &args, std::function<void(const AdbResult &)> cb);

    // adb forward：把本机 TCP 端口映射到设备端的 tcp/localabstract 端点。
    // 视频/控制/音频各占一条，互不阻塞（低延迟 H.264 流不能被控制命令排队卡住）。
    void ensureForward(const QString &serial, int localPort, const QString &remoteSpec,
                       std::function<void(bool)> cb);
    void dropForward(int localPort);

    const QVector<DeviceInfo> &devices() const { return m_devices; }
    DeviceInfo device(const QString &serial) const;

signals:
    void devicesChanged(const QVector<ad::DeviceInfo> &devices);
    void log(const QString &line);

private:
    void pollDevices();

    QVector<DeviceInfo> m_devices;
    class Worker;
    Worker *m_worker = nullptr;
    class Poller;
    Poller *m_poller = nullptr;
};

} // namespace ad

Q_DECLARE_METATYPE(ad::DeviceInfo)
Q_DECLARE_METATYPE(QVector<ad::DeviceInfo>)
Q_DECLARE_METATYPE(ad::AdbResult)