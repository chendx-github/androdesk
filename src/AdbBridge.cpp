#include "AdbBridge.h"

#include <QDateTime>
#include <QDebug>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QThread>
#include <QTimer>

#include <atomic>

namespace ad {

QString AdbBridge::adbPath() {
    // 优先环境变量，其次 PATH 里的 adb（这台机器是 /usr/lib/android-sdk/platform-tools/adb）
    const QByteArray env = qgetenv("ANDRODESK_ADB");
    if (!env.isEmpty()) return QString::fromLocal8Bit(env);
    return QStringLiteral("adb");
}

AdbResult AdbBridge::runBlocking(const QStringList &args, int timeoutMs) {
    AdbResult r;
    QProcess p;
    QProcessEnvironment e = QProcessEnvironment::systemEnvironment();
    p.setProcessEnvironment(e);
    p.start(adbPath(), args);
    if (!p.waitForStarted(4000)) {
        r.error = QStringLiteral("无法启动 adb（%1）").arg(adbPath());
        return r;
    }
    if (!p.waitForFinished(timeoutMs)) {
        p.kill();
        p.waitForFinished(1000);
        r.error = QStringLiteral("adb 超时 %1ms: adb %2").arg(timeoutMs).arg(args.join(' '));
        r.out = QString::fromLocal8Bit(p.readAllStandardOutput() + p.readAllStandardError());
        return r;
    }
    r.out = QString::fromLocal8Bit(p.readAllStandardOutput() + p.readAllStandardError());
    r.code = p.exitCode();
    r.ok = (p.exitStatus() == QProcess::NormalExit) && r.code == 0;
    return r;
}

// ------------------------------------------------------------------ Worker

// 后台线程：所有阻塞 adb 调用都排在这里（单线程串行，避免多条命令互相打断）。
class AdbBridge::Worker : public QObject {
    Q_OBJECT
public:
    void run(const QStringList &args, int timeoutMs,
             std::function<void(const AdbResult &)> cb) {
        const AdbResult r = AdbBridge::runBlocking(args, timeoutMs);
        if (cb) {
            // cb 捕获的是 UI 侧对象；用 queued 调用确保回到创建线程执行。
            QMetaObject::invokeMethod(this, [cb, r]() { cb(r); }, Qt::QueuedConnection);
        }
    }
};

// ------------------------------------------------------------------ Poller

// 设备轮询：每 2s 跑一次 `adb devices -l`，变化才发信号（避免 UI 频繁重排）。
class AdbBridge::Poller : public QObject {
    Q_OBJECT
public:
    explicit Poller(AdbBridge *owner) : m_owner(owner) {
        m_timer = new QTimer(this);
        m_timer->setInterval(2000);
        connect(m_timer, &QTimer::timeout, this, [this]() { poll(); });
    }
    void start() { m_timer->start(); poll(); }
    void stop() { m_timer->stop(); }
    void triggerNow() { poll(); }     // 手动刷新：跳过等待，立刻读一次

signals:
    void parsed(const QVector<ad::DeviceInfo> &list);

private:
    // 为什么不用同步调用：`adb devices` 在 adb server 重启/设备半死时会阻塞数秒，
    // 卡在 UI 线程上就是一次白屏 + 输掉输入分发（源项目 ANR 的同类坑）。
    void poll() {
        if (m_inFlight.exchange(true)) return;   // 上一轮还没回来就跳过，绝不排队堆积
        QThread *t = QThread::create([this]() {
            const AdbResult r = AdbBridge::runBlocking(
                {QStringLiteral("devices"), QStringLiteral("-l")}, 4000);
            const QVector<DeviceInfo> out = parse(r.out);
            m_inFlight = false;
            QMetaObject::invokeMethod(this, [this, out]() { emit parsed(out); },
                                      Qt::QueuedConnection);
        });
        t->setObjectName(QStringLiteral("adb-devices"));
        connect(t, &QThread::finished, t, &QObject::deleteLater);
        t->start();
    }

    static QVector<DeviceInfo> parse(const QString &text) {
        QVector<DeviceInfo> out;
        const QStringList lines = text.split('\n', Qt::SkipEmptyParts);
        for (const QString &line : lines) {
            const QString t = line.trimmed();
            if (t.startsWith(QLatin1String("List of devices")) || t.startsWith(QLatin1String("*")))
                continue;
            const QStringList parts = t.split(QRegularExpression(QStringLiteral("\\s+")),
                                              Qt::SkipEmptyParts);
            if (parts.size() < 2) continue;
            DeviceInfo d;
            d.serial = parts[0];
            d.state = parts[1];
            for (int i = 2; i < parts.size(); ++i) {
                const QString &kv = parts[i];
                const int eq = kv.indexOf(':');
                if (eq <= 0) continue;
                const QString k = kv.left(eq), v = kv.mid(eq + 1);
                if (k == QLatin1String("product")) d.product = v;
                else if (k == QLatin1String("model")) d.model = v;
                else if (k == QLatin1String("device")) d.device = v;
                else if (k == QLatin1String("transport_id")) d.transportId = v;
            }
            out.push_back(d);
        }
        return out;
    }

    AdbBridge *m_owner;
    QTimer *m_timer = nullptr;
    std::atomic_bool m_inFlight{false};
};

// ------------------------------------------------------------------ AdbBridge

AdbBridge::AdbBridge(QObject *parent) : QObject(parent) {
    qRegisterMetaType<ad::DeviceInfo>("ad::DeviceInfo");
    qRegisterMetaType<QVector<ad::DeviceInfo>>("QVector<ad::DeviceInfo>");
    qRegisterMetaType<ad::AdbResult>("ad::AdbResult");
}

AdbBridge::~AdbBridge() { stop(); }

void AdbBridge::start() {
    if (m_poller) return;
    m_poller = new Poller(this);
    connect(m_poller, &Poller::parsed, this, [this](const QVector<DeviceInfo> &list) {
        const bool changed = list.size() != m_devices.size() ||
                             [&] {
                                 for (int i = 0; i < list.size(); ++i) {
                                     if (list[i].serial != m_devices[i].serial ||
                                         list[i].state != m_devices[i].state)
                                         return true;
                                 }
                                 return false;
                             }();
        m_devices = list;
                if (changed) {
                    QStringList names;
                    for (const auto &d : m_devices)
                        names << QStringLiteral("%1(%2,%3)").arg(d.serial, d.state,
                                                                  d.model.isEmpty() ? d.product : d.model);
                    const QString line = QStringLiteral("adb devices: %1")
                                                 .arg(names.isEmpty() ? QStringLiteral("无") : names.join(' '));
                    qInfo().noquote() << line;
                    emit log(line);
                    emit devicesChanged(m_devices);
                }
    });
    m_poller->start();
    qInfo().noquote() << QStringLiteral("adb bridge started adb=%1").arg(adbPath());
}

void AdbBridge::refreshDevicesNow() {
    if (m_poller) m_poller->triggerNow();
}

void AdbBridge::stop() {
    if (m_poller) {
        m_poller->stop();
        m_poller->deleteLater();
        m_poller = nullptr;
    }
}

void AdbBridge::asyncRun(const QStringList &args, std::function<void(const AdbResult &)> cb) {
    // ★ 回调必须回到本对象所在的线程（UI 线程）。之前在 worker 线程里直接调 cb，
    //   于是 DeviceSession（UI 线程的对象）在别的线程里被创建 QTcpSocket 子对象，
    //   Qt 报 "Cannot create children for a parent that is in a different thread"，
    //   套接字跑错线程 → 信号槽跨线程、共享状态没锁。
    AdbBridge *self = this;
    QThread *t = QThread::create([args, cb, self]() {
        const AdbResult r = AdbBridge::runBlocking(args, 15000);
        QMetaObject::invokeMethod(self, [cb, r] { if (cb) cb(r); }, Qt::QueuedConnection);
    });
    t->setObjectName(QStringLiteral("adb-run"));
    connect(t, &QThread::finished, t, &QObject::deleteLater);
    t->start();
}

void AdbBridge::asyncShell(const QString &serial, const QString &cmd,
                           std::function<void(const AdbResult &)> cb) {
    asyncRun({QStringLiteral("-s"), serial, QStringLiteral("shell"), cmd}, std::move(cb));
}

void AdbBridge::ensureForward(const QString &serial, int localPort, const QString &remoteSpec,
                              std::function<void(bool)> cb) {
    // 先删后建：adb forward 对同一端口重复执行会失败（already in use）。
    AdbBridge *self = this;
    QThread *t = QThread::create([serial, localPort, remoteSpec, cb, self]() {
        AdbBridge::runBlocking({QStringLiteral("-s"), serial, QStringLiteral("forward"),
                                QStringLiteral("--remove"), QStringLiteral("tcp:%1").arg(localPort)}, 5000);
        const AdbResult r = AdbBridge::runBlocking(
            {QStringLiteral("-s"), serial, QStringLiteral("forward"),
             QStringLiteral("tcp:%1").arg(localPort), remoteSpec}, 6000);
        const bool ok = r.ok;
        QMetaObject::invokeMethod(self, [cb, ok, localPort, remoteSpec, r] {
            qInfo().noquote() << QStringLiteral("forward tcp:%1 -> %2 ok=%3 %4")
                                     .arg(localPort).arg(remoteSpec).arg(ok).arg(r.out.trimmed());
            if (cb) cb(ok);
        }, Qt::QueuedConnection);
    });
    t->setObjectName(QStringLiteral("adb-forward"));
    connect(t, &QThread::finished, t, &QObject::deleteLater);
    t->start();
}

void AdbBridge::dropForward(int localPort) {
    QThread *t = QThread::create([localPort]() {
        AdbBridge::runBlocking({QStringLiteral("forward"), QStringLiteral("--remove"),
                                QStringLiteral("tcp:%1").arg(localPort)}, 4000);
    });
    connect(t, &QThread::finished, t, &QObject::deleteLater);
    t->start();
}

DeviceInfo AdbBridge::device(const QString &serial) const {
    for (const auto &d : m_devices)
        if (d.serial == serial) return d;
    return DeviceInfo();
}

void AdbBridge::pollDevices() { /* 轮询由 Poller 负责 */ }

} // namespace ad

#include "AdbBridge.moc"