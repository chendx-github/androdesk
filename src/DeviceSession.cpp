#include "DeviceSession.h"

#include "LatencyStats.h"
#include <QRandomGenerator>
#include <QCoreApplication>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QTcpSocket>
#include <QTimer>
#include <QTime>

#include <chrono>
#include <cstdint>

namespace ad {

// token / dex 路径：开发期从项目 build/ 目录读；打包后由环境变量指定。
static QString findFile(const QStringList &candidates) {
    for (const QString &p : candidates) {
        if (QFile::exists(p)) return QFileInfo(p).absoluteFilePath();
    }
    return {};
}

// 主机单调时钟（纳秒）。与设备 System.nanoTime() 同一时钟类型，只差一个固定 offset。
static qint64 monoNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

static QString serverToken() {
    const QByteArray env = qgetenv("ANDRODESK_TOKEN");
    if (!env.isEmpty()) return QString::fromLocal8Bit(env).trimmed();
    const QString appDir = QCoreApplication::applicationDirPath();
    const QString p = findFile({appDir + "/../build/token.txt",
                                appDir + "/token.txt",
                                QDir::currentPath() + "/build/token.txt",
                                QDir::homePath() + "/code/c/androdesk/build/token.txt"});
    if (p.isEmpty()) {
        qWarning() << "找不到 token.txt（先跑 tools/build-server.sh）";
        return {};
    }
    QFile f(p);
    if (!f.open(QIODevice::ReadOnly)) return {};
    return QString::fromUtf8(f.readAll()).trimmed();
}

static QString serverDex() {
    const QByteArray env = qgetenv("ANDRODESK_DEX");
    if (!env.isEmpty()) return QString::fromLocal8Bit(env);
    const QString appDir = QCoreApplication::applicationDirPath();
    // ★ 2026-11-25：候选路径补齐。build-server.sh 的产物是 `build/server/androdesk.dex`，
    //   而宿主可执行文件在 `build/` 下 —— 原来少了 appDir+"/server/..." 这一条，
    //   于是"拉了 dex 但宿主找不到"，表现为插新机/手机重启后永远拉不起受控端。
    const QString p = findFile({appDir + "/server/androdesk.dex",
                                appDir + "/androdesk.dex",
                                appDir + "/../build/server/androdesk.dex",
                                QDir::currentPath() + "/build/server/androdesk.dex",
                                QDir::currentPath() + "/server/androdesk.dex",
                                QDir::homePath() + "/code/c/androdesk/build/server/androdesk.dex"});
    return p;
}

DeviceSession::DeviceSession(AdbBridge *adb, DeviceInfo dev, int portIndex, QObject *parent)
    : QObject(parent), m_adb(adb), m_dev(std::move(dev)), m_portIndex(portIndex) {
    // 会话标识：pid + 随机串。同一进程里只会有一个 DeviceSession，所以 pid 就够区分进程了
    m_sessionId = QStringLiteral("%1-%2")
                      .arg(qint64(QCoreApplication::applicationPid()))
                      .arg(QRandomGenerator::global()->generate(), 8, 16, QLatin1Char('0'));
    // 每台设备一对本地端口（控制 + 视频），都转发到设备上的同一个监听端口。
    m_localCtl = 12700 + m_portIndex * 10;
    m_localVid = 12701 + m_portIndex * 10;
}

DeviceSession::~DeviceSession() {
    stop();
    qDeleteAll(m_streams);
    m_streams.clear();
}

void DeviceSession::start() {
    if (m_started) return;
    m_started = true;
    // 子进程模式：转发与设备端服务由控制进程负责，这里直接连给定端口
    if (m_passive) {
        connectSockets();
        return;
    }
    doForward();
}

void DeviceSession::connectExternal(int ctlPort, int vidPort) {
    m_passive = true;                 // 外部端口总意味着"转发不在本进程管"
    m_localCtl = ctlPort;
    m_localVid = vidPort;
    qInfo().noquote() << QStringLiteral("子进程会话：直连 127.0.0.1 ctl=%1 vid=%2 serial=%3")
                             .arg(ctlPort).arg(vidPort).arg(m_dev.serial);
}

void DeviceSession::stop() {
    if (m_ctl) {
        m_ctl->disconnectFromHost();
        m_ctl->deleteLater();
        m_ctl = nullptr;
    }
    if (m_vid) {
        m_vid->disconnectFromHost();
        m_vid->deleteLater();
        m_vid = nullptr;
    }
    m_ctlReady = m_vidReady = false;
    // 子进程不能拆转发：那是控制进程的全局资源，拆了其它子进程全断
    if (m_adb && !m_passive) {
        m_adb->dropForward(m_localCtl);
        m_adb->dropForward(m_localVid);
    }
}

void DeviceSession::doForward() {
    if (!m_adb) return;
    m_adb->ensureForward(m_dev.serial, m_localCtl, QStringLiteral("tcp:%1").arg(DEV_PORT),
                         [this](bool ok) {
                             if (!ok) {
                                 qWarning() << "ctl forward 失败" << m_dev.serial;
                                 return;
                             }
                             m_adb->ensureForward(m_dev.serial, m_localVid,
                                                  QStringLiteral("tcp:%1").arg(DEV_PORT),
                                                  [this](bool ok2) {
                                                      if (!ok2) {
                                                          qWarning() << "vid forward 失败";
                                                          return;
                                                      }
                                                      ensureServer();
                                                  });
                         });
}

void DeviceSession::restartServer() {
    qInfo().noquote() << QStringLiteral("受控端：手动重新下发 serial=%1").arg(m_dev.serial);
    m_serverNote.clear();
    // 先杀掉旧进程（端口被占但不再 accept 的僵死实例会让探测永远失败）
    m_adb->asyncShell(m_dev.serial,
                      QStringLiteral("kill -9 $(pidof androdesk-server) 2>/dev/null; true"),
                      [this](const AdbResult &) {
                          m_serverAlive = false;
                          emit serverState(m_dev.serial, false, QString());
                          // ★ 必须走 doForward()，不能直接 ensureServer()：
                          //   "手机刚插上 / 刚重启 / 拔插过后" adb forward 规则已经没了，
                          //   此时服务端即使拉活了，主机连 127.0.0.1:127xx 也永远 ECONNREFUSED，
                          //   而 ensureServer() 只查 pidof（活着就直接 connect）→ 死循环，
                          //   表现就是"受控端 alive=1 但窗口永远黑屏、也不报错"（实测踩过）。
                          //   doForward() 链尾自带 ensureServer()。
                          m_reconnects = 1;
                          m_connectFails = 0;
                          doForward();
                      });
}

void DeviceSession::ensureServer() {
    if (!m_adb) return;          // 子进程模式：服务端归控制进程管
    m_adb->asyncShell(m_dev.serial, QStringLiteral("pidof androdesk-server"),
                      [this](const AdbResult &r) {
                          const bool alive = r.ok && !r.out.trimmed().isEmpty();
                          qInfo().noquote() << QStringLiteral("server alive=%1 serial=%2")
                                                   .arg(alive).arg(m_dev.serial);
                          m_serverAlive = alive;
                          if (alive) {
                              m_serverNote.clear();
                              emit serverState(m_dev.serial, true, QString());
                              connectSockets();
                              return;
                          }
                          const QString dex = serverDex();
                          const QString token = serverToken();
                          if (dex.isEmpty() || token.isEmpty()) {
                              m_serverNote = dex.isEmpty() ? "缺 androdesk.dex"
                                                           : "缺 token.txt";
                              qWarning().noquote()
                                      << QStringLiteral("缺 dex 或 token，无法拉起设备端服务（%1）")
                                             .arg(m_serverNote);
                              emit serverState(m_dev.serial, false, m_serverNote);
                              return;
                          }
                          qInfo().noquote() << QStringLiteral("受控端：push %1 → %2")
                                                   .arg(dex, m_dev.serial);
                          // 推 dex → setsid 后台拉起（nohup 会占住 adb 连接不返回）
                          m_adb->asyncRun({QStringLiteral("-s"), m_dev.serial, QStringLiteral("push"),
                                           dex, QStringLiteral("/data/local/tmp/androdesk.dex")},
                                          [this, token](const AdbResult &p) {
                                              if (!p.ok) {
                                                  m_serverNote = "push dex 失败";
                                                  qWarning() << "push dex 失败" << p.out;
                                                  emit serverState(m_dev.serial, false,
                                                                   m_serverNote);
                                                  return;
                                              }
                                              const QString cmd = QStringLiteral(
                                                      "setsid sh -c 'CLASSPATH=/data/local/tmp/"
                                                      "androdesk.dex app_process /system/bin "
                                                      "--nice-name=androdesk-server "
                                                      "com.androdesk.server.Main --port %1 --token %2' "
                                                      "</dev/null >/data/local/tmp/androdesk.log 2>&1 &")
                                                          .arg(DEV_PORT).arg(token);
                                              m_adb->asyncShell(m_dev.serial, cmd,
                                                                [this, token](const AdbResult &res) {
                                                                    Q_UNUSED(token);
                                                                    // 等监听就绪再连（服务端 accept 前连接会被拒）
                                                                    QTimer::singleShot(700, this, [this] {
                                                                        m_adb->asyncShell(
                                                                            m_dev.serial,
                                                                            QStringLiteral("pidof androdesk-server"),
                                                                            [this](const AdbResult &r2) {
                                                                                m_serverAlive = r2.ok
                                                                                    && !r2.out.trimmed().isEmpty();
                                                                                if (!m_serverAlive) {
                                                                                    m_serverNote = "启动命令失败";
                                                                                }
                                                                                emit serverState(
                                                                                    m_dev.serial,
                                                                                    m_serverAlive,
                                                                                    m_serverNote);
                                                                                connectSockets();
                                                                            });
                                                                    });
                                                                    Q_UNUSED(res);
                                                                });
                                          });
                      });
}

void DeviceSession::connectSockets() {
    const QString token = serverToken();

    // ★ 2026-11-25：重连必须**先收掉旧 socket**，而且每个信号都要按 socket 身份过滤。
    //   旧写法直接把 m_vid/m_ctl 指向新对象，老 socket 还活着、它的 disconnected 之后照样
    //   触发 → 把"当前这条好好的连接"标记成未就绪并再排一轮重连，于是无限抖动
    //   （实测：1 分钟里 ctl connected 352 次，宿主菜单上的受控端状态一直在闪）。
    if (m_vid) { m_vid->disconnect(this); m_vid->abort(); m_vid->deleteLater(); m_vid = nullptr; }
    if (m_ctl) { m_ctl->disconnect(this); m_ctl->abort(); m_ctl->deleteLater(); m_ctl = nullptr; }

    m_vid = new QTcpSocket(this);
    QTcpSocket *vidSock = m_vid;
    connect(m_vid, &QTcpSocket::connected, this, [this, token, vidSock] {
        if (vidSock != m_vid) return;
        m_connectFails = 0;
        m_vid->write(QStringLiteral("TOKEN %1\nROLE vid %2\n").arg(token, m_sessionId).toUtf8());
        m_vid->flush();
        m_vidReady = true;
        qInfo() << "vid connected" << m_dev.serial;
        emit readyChanged(connected());
    });
    connect(m_vid, &QTcpSocket::readyRead, this, &DeviceSession::onVidReady);
    connect(m_vid, &QTcpSocket::disconnected, this, [this, vidSock] {
        if (vidSock != m_vid) return;         // 陈旧 socket 的迟到信号：忽略
        m_vidReady = false;
        scheduleReconnect("vid");
    });
    // ★ 连不上不能不管：Qt 对"从未建立过"的连接**只发 errorOccurred，不发 disconnected()**，
    //   原来没接这个信号 → 重连链在第一次 ECONNREFUSED 就永久静默死亡，
    //   症状正是"插上手机开窗口没画面、也没有任何错误提示"（实测：adb forward 规则被拔插清掉）。
    connect(m_vid, &QTcpSocket::errorOccurred, this,
            [this, vidSock](QAbstractSocket::SocketError e) {
                if (vidSock != m_vid) return;
                if (m_vid->state() == QAbstractSocket::ConnectedState) return;
                m_vidReady = false;
                ++m_connectFails;
                qWarning().noquote() << QStringLiteral(
                                            "vid connect error port=%1 err=%2(%3) "
                                            "fails=%4 attempt=%5 serial=%6")
                                            .arg(m_localVid)
                                            .arg(int(e))
                                            .arg(m_vid->errorString())
                                            .arg(m_connectFails)
                                            .arg(m_reconnects)
                                            .arg(m_dev.serial);
                scheduleReconnect("vid-connect");
            });
    m_vid->connectToHost(QStringLiteral("127.0.0.1"), quint16(m_localVid));

    m_ctl = new QTcpSocket(this);
    QTcpSocket *ctlSock = m_ctl;
    connect(m_ctl, &QTcpSocket::connected, this, [this, token, ctlSock] {
        if (ctlSock != m_ctl) return;
        m_connectFails = 0;
        m_ctl->write(QStringLiteral("TOKEN %1\nROLE ctl %2\n").arg(token, m_sessionId).toUtf8());
        m_ctl->flush();
        m_ctlHandshook = true;
        qInfo() << "ctl connected" << m_dev.serial;
    });
    connect(m_ctl, &QTcpSocket::readyRead, this, &DeviceSession::onCtlReady);
    connect(m_ctl, &QTcpSocket::disconnected, this, [this, ctlSock] {
        if (ctlSock != m_ctl) return;         // 陈旧 socket 的迟到信号：忽略
        m_ctlReady = false;
        scheduleReconnect("ctl");
    });
    // 同上：连不上的失败也要进重连链，否则控制通道会永久静默（开窗口 = 黑屏、无提示）
    connect(m_ctl, &QTcpSocket::errorOccurred, this,
            [this, ctlSock](QAbstractSocket::SocketError e) {
                if (ctlSock != m_ctl) return;
                if (m_ctl->state() == QAbstractSocket::ConnectedState) return;
                m_ctlReady = false;
                ++m_connectFails;
                qWarning().noquote() << QStringLiteral(
                                            "ctl connect error port=%1 err=%2(%3) "
                                            "fails=%4 attempt=%5 serial=%6")
                                            .arg(m_localCtl)
                                            .arg(int(e))
                                            .arg(m_ctl->errorString())
                                            .arg(m_connectFails)
                                            .arg(m_reconnects)
                                            .arg(m_dev.serial);
                scheduleReconnect("ctl-connect");
            });
    connect(m_ctl, &QTcpSocket::connected, this, [this, token, ctlSock] {
        if (ctlSock != m_ctl) return;
        // 服务端回 "OK ready uid=2000" 之后才发命令，避免时序竞态
        QTimer::singleShot(120, this, [this, ctlSock] {
            if (ctlSock != m_ctl) return;
            m_ctlReady = true;
            // 带时间戳的 PING：服务端回显两端 nanosecond，用它估 clockOffset（见 dispatchCtlLine）。
            // 每次 ctl 连上都重新校一遍（adb forward 重建后 RTT 会变）。
            m_bestRttNs = 1e18;
            sendCtl(QStringLiteral("PING %1").arg(monoNs()));
            flushCtl();
            emit readyChanged(connected());
        });
        Q_UNUSED(token);
    });
    m_ctl->connectToHost(QStringLiteral("127.0.0.1"), quint16(m_localCtl));
}

void DeviceSession::scheduleReconnect(const char *why) {
    if (!m_started || m_reconnectPending) return;
    m_reconnectPending = true;
    ++m_reconnects;
    // 前几轮只重连（等服务起来），超过 3 轮就重新走一遍"确认/拉起服务"。
    // ★ 另外：只要"根本没连上"过（connect error），说明大概率是 adb forward 规则没了，
    //   不必等 3 轮，两次就重建转发（快速自愈）。
    const bool full = m_reconnects > 3 || m_connectFails >= 2;
    const int delay = qMin(3000, 400 * m_reconnects);
    qWarning().noquote() << QStringLiteral("%1 disconnected serial=%2 attempt=%3 delay=%4ms%5")
                                .arg(why, m_dev.serial).arg(m_reconnects).arg(delay)
                                .arg(full ? QStringLiteral("（重新拉起服务）") : QString());
    emit readyChanged(false);
    QTimer::singleShot(delay, this, [this, full] {
        m_reconnectPending = false;
        if (!m_started) return;
        if (m_ctl) { m_ctl->abort(); m_ctl->deleteLater(); m_ctl = nullptr; }
        if (m_vid) { m_vid->abort(); m_vid->deleteLater(); m_vid = nullptr; }
        m_ctlHandshook = m_vidHandshaked = false;
        // ★ 2026-11-25：重连到第 3 轮之后必须**重做端口转发**，不能只 ensureServer()。
        //   手机重启会清掉 `adb forward` 规则：此时服务端即使活着，主机连 127.0.0.1:127xx 也永远
        //   ECONNREFUSED；而 ensureServer() 只检查 pidof（活着就直接 connectSockets）→ 死循环，
        //   表现就是"手机重启后再也控制不了"。doForward() 会先 --remove 再重建，然后才走 ensureServer。
        // 子进程模式没有转发可重建（forward 归控制进程），只能重连
        if (m_passive) {
            connectSockets();
            return;
        }
        if (full) { m_reconnects = 1; m_connectFails = 0; doForward(); } else connectSockets();
    });
}

// 健康检查：设备还插着、服务端也活着，但会话既没连上也没有重连在排。
// 成因：拔插时设备只是短暂缺席（不足 3 次轮询）→ Shell 没销毁会话，而 adb forward
// 规则已被系统清掉 → 这个 "冻住" 的会话永远不会再自己 start() 一次。
void DeviceSession::healthCheck() {
    if (!m_started || m_reconnectPending || connected()) return;
    qInfo().noquote() << QStringLiteral("会话健康检查：未连接且无重连在排 → 重建转发 serial=%1")
                             .arg(m_dev.serial);
    m_reconnects = 1;
    m_connectFails = 0;
    doForward();
}

void DeviceSession::onCtlReady() {
    while (m_ctl->canReadLine()) {
        const QString line = QString::fromUtf8(m_ctl->readLine());
        dispatchCtlLine(line.trimmed());
    }
}

// 控制通道的回复分派：短行记日志；APPS/ICON 这类结构化回复转成信号。
void DeviceSession::dispatchCtlLine(const QString &line) {
    if (line.isEmpty()) return;

    // "OK pong <设备nanoTime> <主机nanoTime 原样回显>"：估两端时钟差。
    // 只用最小 RTT 的那次样本（RTT 里的排队抖动会等量污染 offset）。
    if (line.startsWith(QLatin1String("OK pong "))) {
        const QStringList f = line.split(' ', Qt::SkipEmptyParts);
        if (f.size() >= 4) {
            bool ok1 = false, ok2 = false;
            const qint64 devNs = f[2].toLongLong(&ok1);
            const qint64 hostSentNs = f[3].toLongLong(&ok2);
            const qint64 nowNs = monoNs();
            if (ok1 && ok2) {
                const double rtt = double(nowNs - hostSentNs);
                if (rtt > 0 && rtt < m_bestRttNs) {
                    m_bestRttNs = rtt;
                    // 设备时间戳是在「主机发出」与「主机收到」的中点产生的
                    m_clockOffsetNs = double(devNs) - (double(hostSentNs) + rtt / 2.0);
                    m_clockReady = true;
                    st().noteClock(m_dev.serial, m_clockOffsetNs / 1e6, rtt / 1e6);
                }
                // 下一个样本（前几次 RTT 通常虚高，多采几轮降到真实值）
                // 最多校 10 轮：adb forward 上首次 PING 常被排到几十毫秒，
                // 但无限重校会刷屏（而且样本已经收敛后没必要再采样）。
                if (m_bestRttNs > 2e5 && ++m_clockTries < 10) {
                    QTimer::singleShot(200, this, [this] {
                        if (!m_ctl || m_ctl->state() != QAbstractSocket::ConnectedState) return;
                        sendCtl(QStringLiteral("PING %1").arg(monoNs()));
                        flushCtl();
                    });
                }
            }
        }
        return;
    }

    if (line.startsWith(QLatin1String("USER "))) {          // "USER <id> <名字>"
        bool ok = false;
        const int id = line.mid(5, line.indexOf(' ', 5) - 5).toInt(&ok);
        if (ok) m_usersPending.push_back(id);
        return;
    }
    if (line.startsWith(QLatin1String("END users"))) {
        if (!m_usersPending.contains(0)) m_usersPending.prepend(0);
        QStringList us;
        for (int u : m_usersPending) us << QString::number(u);
        qInfo().noquote() << QStringLiteral("users serial=%1 -> [%2]")
                                 .arg(m_dev.serial, us.join(','));
        emit usersLoaded(m_dev.serial, m_usersPending);
        m_usersPending.clear();
        return;
    }
    if (line.startsWith(QLatin1String("APPS "))) {
        // "APPS <count> <user>"：user 由服务端回写（客户端并发请求多个 user 时不能自己记）
        const QString rest = line.mid(5);
        m_appsReplyUser = rest.section(' ', 1, 1).toInt();
        m_appsPending.clear();
        return;
    }
    if (line.startsWith(QLatin1String("APP "))) {           // "APP <pkg> <act> <b64label>"
        // 手工切三段（base64 里不会出现空格，但要防标签为空导致字段塌陷）
        const int s1 = line.indexOf(' ');
        const int s2 = line.indexOf(' ', s1 + 1);
        if (s1 > 0 && s2 > s2 - 1 && s2 < line.size()) {
            AppEntry e;
            e.pkg = line.mid(s1 + 1, s2 - s1 - 1);
            const int s3 = line.indexOf(' ', s2 + 1);
            e.activity = line.mid(s2 + 1, (s3 > 0 ? s3 : line.size()) - s2 - 1);
            const QString b64 = s3 > 0 ? line.mid(s3 + 1) : QString();
            e.label = QString::fromUtf8(QByteArray::fromBase64(b64.toUtf8()));
            if (e.label.isEmpty()) e.label = e.pkg;
            m_appsPending.push_back(e);
        }
        return;
    }
    if (line.startsWith(QLatin1String("END apps"))) {
        const int uid = m_appsReplyUser;
        for (auto &e : m_appsPending) e.userId = uid;
        qInfo().noquote() << QStringLiteral("apps loaded serial=%1 user=%2 count=%3")
                                 .arg(m_dev.serial).arg(uid).arg(m_appsPending.size());
        emit appsLoaded(m_dev.serial, uid, m_appsPending);
        m_appsPending.clear();
        m_appsExpected = -1;
        return;
    }
    if (line.startsWith(QLatin1String("CLIP "))) {           // "CLIP <b64|->"
        const QString rest = line.mid(5).trimmed();
        const QString text = (rest == QLatin1String("-") || rest.isEmpty())
                                 ? QString()
                                 : QString::fromUtf8(QByteArray::fromBase64(rest.toLatin1()));
        emit clipboardFromDevice(text);
        return;
    }
    // 剪贴板图片落盘失败：必须打出来，否则主机侧只看到“发出去了”，永远不知道没存上
    if (line.startsWith(QLatin1String("ERR img"))) {
        qWarning().noquote() << QStringLiteral("图片落盘失败 device=%1").arg(line);
        return;
    }
    if (line.startsWith(QLatin1String("OK img "))) {        // "OK img <winId> <path> <bytes>"
        const int s1 = line.indexOf(' ');
        const int s2 = line.indexOf(' ', s1 + 1);
        const int s3 = s2 > 0 ? line.indexOf(' ', s2 + 1) : -1;
        if (s1 > 0 && s2 > 0 && s3 > 0) {
            const int winId = line.mid(s2 + 1, s3 - s2 - 1).toInt();
            const QString path = line.mid(s3 + 1).section(' ', 0, 0);
            const int bytes = line.mid(s3 + 1).section(' ', 1, 1).toInt();
            qInfo().noquote() << QStringLiteral("图片已落盘 win=%1 path=%2 bytes=%3")
                                     .arg(winId).arg(path).arg(bytes);
            emit imageSaved(winId, path, bytes);
        }
        return;
    }
    if (line.startsWith(QLatin1String("ICON "))) {          // "ICON <pkg> <b64|->"
        const int s1 = line.indexOf(' ');
        const int s2 = line.indexOf(' ', s1 + 1);
        if (s1 > 0 && s2 > 0) {
            const QString pkg = line.mid(s1 + 1, s2 - s1 - 1);
            const QString rest = line.mid(s2 + 1);
            const QByteArray png = (rest == QLatin1String("-") || rest.isEmpty())
                                           ? QByteArray()
                                           : QByteArray::fromBase64(rest.toUtf8());
            emit iconLoaded(pkg, png);
        }
        return;
    }
    // 屏态回复：`OK power on|off`（刚设完）或 `OK powerstate on|off|unknown`（主动查）。
    // 建屏回复：`OK open <winId> display=<id> [reused=1] [uhid=0|1] [sb=<px>]`。
    // 只取 display 和 sb（状态栏像素高度）：主机靠 sb 把顶部系统装饰那条从画面里裁掉。
    if (line.startsWith(QLatin1String("OK open "))) {        // "OK open <winId> display=<id> [sb=<px>]"
        const int di = line.indexOf(QLatin1String("display="));
        const int si = line.indexOf(QLatin1String("sb="));
        const QString wid = line.mid(8).section(QLatin1Char(' '), 0, 0);
        const int winId = wid.toInt();
        const int sb = si > 0 ? line.mid(si + 3).section(QLatin1Char(' '), 0, 0).toInt() : 0;
        if (winId > 0) m_statusBarPx.insert(winId, qMax(0, sb));
        qInfo().noquote() << QStringLiteral("建屏已就绪 win=%1 display=%2 状态栏=%3px（用于顶部裁切）")
                                 .arg(winId)
                                 .arg(di > 0 ? line.mid(di + 8).section(QLatin1Char(' '), 0, 0)
                                             : QStringLiteral("?"))
                                 .arg(sb);
        return;
    }
    if (line.startsWith(QLatin1String("OK powerstate "))) {
        const QString st = line.mid(14).trimmed();
        qInfo().noquote() << QStringLiteral("屏态回读 %1").arg(st);
        emit screenPowerState(st);
        return;
    }
    if (line.startsWith(QLatin1String("OK power "))) {
        const QString st = line.mid(9).trimmed();
        qInfo().noquote() << QStringLiteral("屏态设置成功 %1").arg(st);
        emit screenPowerState(st);
        return;
    }
    if (line.startsWith(QLatin1String("ERR"))) {
        qWarning().noquote() << QStringLiteral("ctl <- %1").arg(line);
        // 旧版设备服务不认识 POWERSTATE（升级主机没重启服务时就是这个错）：
        // 当成“未知”交给 Shell 退回 dumpsys，别让屏幕开关一直卡在旧状态。
        if (line.contains(QLatin1String("POWERSTATE")))
            emit screenPowerState(QStringLiteral("unknown"));
        return;
    }
    qInfo().noquote() << QStringLiteral("ctl <- %1").arg(line.left(160));
}

// 视频帧：'V' + int winId + int flags + long ptsUs + int len + payload（全 big-endian）
void DeviceSession::onVidReady() {
    m_vidBuf += m_vid->readAll();
    for (;;) {
        if (m_vidBuf.size() < 9) break;
        const uchar *h = reinterpret_cast<const uchar *>(m_vidBuf.constData());
        // 'R' + int winId + int rot：旋转变化（9 字节）。和帧共用一条流，所以两种包都要认。
        if (h[0] == 'R') {
            auto r32 = [&](int off) -> quint32 {
                return (quint32(h[off]) << 24) | (quint32(h[off + 1]) << 16) |
                       (quint32(h[off + 2]) << 8) | quint32(h[off + 3]);
            };
            const int rid = int(r32(1));
            const int rot = int(r32(5));
            m_vidBuf.remove(0, 9);
            qInfo().noquote() << QStringLiteral("旋转通知 win=%1 rot=%2").arg(rid).arg(rot);
            emit rotationChanged(rid, rot);
            continue;
        }
        if (m_vidBuf.size() < 21) break;
        if (h[0] != 'V') {
            qWarning() << "帧头异常，丢弃缓冲" << int(h[0]);
            m_vidBuf.clear();
            break;
        }
        auto rd32 = [&](int off) -> quint32 {
            return (quint32(h[off]) << 24) | (quint32(h[off + 1]) << 16) |
                   (quint32(h[off + 2]) << 8) | quint32(h[off + 3]);
        };
        auto rd64 = [&](int off) -> qint64 {
            quint64 v = 0;
            for (int i = 0; i < 8; ++i) v = (v << 8) | h[off + i];
            return qint64(v);
        };
        const int winId = int(rd32(1));
        const int flags = int(rd32(5));
        const qint64 ptsUs = rd64(9);
        const quint32 len = rd32(17);
        if (size_t(m_vidBuf.size()) < 21 + len) break;
        const QByteArray payload = m_vidBuf.mid(21, int(len));
        m_vidBuf.remove(0, 21 + int(len));

        const qint64 recvNs = monoNs();
        WindowStream *ws = m_streams.value(winId);
        if (!ws) {
            // 不是我们 openWindow 过的 winId（典型：上一台主机会话遗留的孤儿屏还在推帧）。
            // 不能给它建流 —— 没有 CSD 解不出画面，只会刷屏 `non-existing PPS 0 referenced`。
            static int dropped = 0;
            if (++dropped <= 3)
                qWarning().noquote() << QStringLiteral("丢弃未知 winId 的帧 win=%1（孤儿屏？）")
                                            .arg(winId);
            continue;
        }
        ws->arrivalNs = recvNs;
        if (ws->inputNs > 0 && flags != 2) {
            // 「输入注入 → 首帧到主机」：用户体感最相关的一段（不含主机合成与显示器扫描）
            const double inputMs = double(recvNs - ws->inputNs) / 1e6;
            if (inputMs >= 0 && inputMs < 2000) st().add(Stage::Input, inputMs);
            ws->inputNs = 0;
        }
        ++ws->frames;
        ws->arrivalMs = double(QTime::currentTime().msecsSinceStartOfDay());
        ws->recentMs.append(ws->arrivalMs);
        while (!ws->recentMs.isEmpty() && ws->arrivalMs - ws->recentMs.first() > 1000.0)
            ws->recentMs.removeFirst();

        if (flags == 2) {                     // CSD（SPS+PPS）
            // CSD 变了 = 设备侧换了分辨率（RESIZE 会重建编码器）。extradata 里带着 SPS，
            // 改不了，只能把解码器整个重开 —— 否则会一直解不出帧（实测：只存不重开时
            // 主机侧再也没有"h264 输出格式"日志，画面停在旧尺寸）。
            if (ws->dec.ready() && ws->csd != payload) {
                qInfo().noquote() << QStringLiteral("CSD 变化（%1B → %2B）→ 重建解码器 win=%3")
                                         .arg(ws->csd.size()).arg(payload.size()).arg(winId);
                ws->dec.close();
            }
            ws->csd = payload;
            if (!ws->dec.ready()) ws->dec.open(payload);
            ws->waitingKey = true;        // 新序列，等 IDR 再解
            continue;
        }
        if (!ws->dec.ready()) {
            // 编码器可能在连接前就发过 CSD：Annex-B 里本来也带 SPS/PPS，直接试解
            ws->dec.open(ws->csd);
        }
        if (flags == 1) ws->waitingKey = false;
        if (ws->waitingKey && flags != 1) continue;

        if (flags != 2) {
            // wire：设备编码完成（pts）→ 主机收到字节。pts 是 MediaCodec 的
            // presentationTimeUs，来自 SurfaceFlinger 的 CLOCK_MONOTONIC（= nanoTime 时基），
            // 减去 clockOffset 就落到主机时钟上。设备如果给不出 pts（=0）就跳过。
            if (ptsUs <= 0 && !m_ptsWarned) {
                // 设备给不出 presentationTimeUs 时无法算 wire（不影响画面，只影响统计精度）
                m_ptsWarned = true;
                qWarning().noquote() << QStringLiteral("stats: 设备 pts=0，wire 一项无法统计 serial=%1")
                                            .arg(m_dev.serial);
            }
            if (m_clockReady && ptsUs > 0) {
                // offset = 设备钟 − 主机钟，所以「设备时刻换到主机钟」是 pts − offset，
                // 写成 pts + offset 会得到 2×offset 的离谱值（实测 6006068747ms）。
                ws->wireMs = (double(recvNs) - (double(ptsUs) * 1000.0 - m_clockOffsetNs)) / 1e6;
                if (ws->wireLogged < 3) {          // 前几帧把原始值打出来，便于判断时钟是否对齐
                    ++ws->wireLogged;
                    qInfo().noquote() << QStringLiteral("stats wire raw win=%1 pts=%2us offset=%3ms "
                                                        "→ wire=%4ms")
                                             .arg(winId).arg(ptsUs)
                                             .arg(m_clockOffsetNs / 1e6, 0, 'f', 1)
                                             .arg(ws->wireMs, 0, 'f', 2);
                }
                st().add(Stage::Wire, ws->wireMs);
            }
            const qint64 t0 = monoNs();
            QImage img = ws->dec.decode(payload);
            ws->decodeMs = double(monoNs() - t0) / 1e6;
            st().add(Stage::Decode, ws->decodeMs);
            st().add(Stage::Convert, ws->dec.lastConvertUs() / 1000.0);
            if (!img.isNull()) {
                ws->img = img;                    // 与解码器缓冲共享，UI 线程同帧内使用
                emit frameReady(winId);
            }
        }
        Q_UNUSED(ptsUs);
    }
}

void DeviceSession::sendCtl(const QString &cmd) {
    m_ctlQueue.enqueue(cmd);
}

void DeviceSession::flushCtl() {
    if (!m_ctl || m_ctl->state() != QAbstractSocket::ConnectedState) return;
    while (!m_ctlQueue.isEmpty()) {
        const QString c = m_ctlQueue.dequeue();
        m_ctl->write(c.toUtf8() + "\n");
        qInfo().noquote() << QStringLiteral("ctl -> %1").arg(c);
    }
    m_ctl->flush();
}

void DeviceSession::requestUsers() {
    sendCtl(QStringLiteral("USERS"));
    flushCtl();
}

void DeviceSession::requestApps(int userId) {
    m_appsRequestedUser = userId;
    sendCtl(QStringLiteral("APPS %1").arg(userId));
    flushCtl();
}

void DeviceSession::setDeviceClipboard(const QString &text) {
    if (text.isEmpty()) return;
    // base64：文本里可能有换行/中文/emoji，行协议扛不住裸文本
    sendCtl(QStringLiteral("CLIPSET %1")
                    .arg(QString::fromLatin1(text.toUtf8().toBase64())));
    flushCtl();
    qInfo().noquote() << QStringLiteral("ctl -> CLIPSET len=%1").arg(text.size());
}

void DeviceSession::requestDeviceClipboard() {
    sendCtl(QStringLiteral("CLIPGET"));
    flushCtl();
}

// 剪贴板图片 → 手机相册。一行 ctl 命令带 base64 PNG：ctl 是单行文本协议，
// 图片在一次粘贴里发生，不在热路径上，所以没必要为它再造一个分块协议。
void DeviceSession::pushImage(int winId, const QByteArray &png) {
    if (png.isEmpty()) return;
    sendCtl(QStringLiteral("PUSHIMG %1 %2").arg(winId).arg(QString::fromLatin1(png.toBase64())));
    flushCtl();
    qInfo().noquote() << QStringLiteral("ctl -> PUSHIMG win=%1 png=%2B b64=%3B")
                             .arg(winId).arg(png.size()).arg((png.size() * 4 + 2) / 3);
}

void DeviceSession::requestIcon(const QString &pkg, int size) {
    sendCtl(QStringLiteral("ICON %1 %2").arg(pkg).arg(size));
    flushCtl();
}

int DeviceSession::openWindow(int w, int h, int dpi, const QString &pkg,
                              const QString &activity, int userId) {
    return openWindowAs(m_nextWin++, w, h, dpi, pkg, activity, userId);
}

int DeviceSession::openWindowAs(int winId, int w, int h, int dpi, const QString &pkg,
                                const QString &activity, int userId) {
    const int id = winId;
    // 记录窗口→流的槽位，保证第一帧之前也有条目（waitingKey 生效）
    if (!m_streams.contains(id)) m_streams.insert(id, new WindowStream());
    sendCtl(QStringLiteral("OPEN %1 %2 %3 %4 %5 %6 %7")
                    .arg(id).arg(w).arg(h).arg(dpi).arg(pkg, activity).arg(userId));
    flushCtl();
    qInfo().noquote() << QStringLiteral("openWindow win=%1 %2x%3@%4 pkg=%5 serial=%6")
                             .arg(id).arg(w).arg(h).arg(dpi).arg(pkg).arg(m_dev.serial);
    return id;
}

void DeviceSession::touchMulti(int winId, int action, int actionIndex, qint64 downTimeMs,
                               const QList<int> &ids, const QList<float> &xs,
                               const QList<float> &ys) {
    if (ids.isEmpty() || ids.size() != xs.size() || ids.size() != ys.size()) return;
    QString cmd = QStringLiteral("MULTI %1 %2 %3 %4")
                      .arg(winId).arg(action).arg(actionIndex).arg(downTimeMs);
    for (int i = 0; i < ids.size(); ++i) {
        cmd += QStringLiteral(" %1:%2:%3").arg(ids[i]).arg(int(xs[i])).arg(int(ys[i]));
    }
    sendCtl(cmd);
    flushCtl();
}

void DeviceSession::setRotationMode(int winId, int mode) {
    sendCtl(QStringLiteral("ROT %1 %2").arg(winId).arg(mode));
    flushCtl();
    qInfo().noquote() << QStringLiteral("ctl -> ROT win=%1 mode=%2（-1=自动 0=竖 1=横）")
                                 .arg(winId).arg(mode);
}

void DeviceSession::suspendWindow(int winId) {
    sendCtl(QStringLiteral("CLOSE %1").arg(winId));
    flushCtl();
}

void DeviceSession::resumeWindow(int winId) {
    if (WindowStream *ws = m_streams.value(winId)) ws->waitingKey = true;
    sendCtl(QStringLiteral("RESUME %1").arg(winId));
    flushCtl();
}

void DeviceSession::resizeWindow(int winId, int w, int h, int dpi) {
    w &= ~1;      // H.264 要求偶数尺寸（奇数会让设备侧静默失败、画面冻住）
    h &= ~1;
    if (WindowStream *ws = m_streams.value(winId)) {
        ws->waitingKey = true;      // 等新的 IDR
        ws->csd.clear();            // 旧 CSD 作废
        ws->img = QImage();
    }
    sendCtl(QStringLiteral("RESIZE %1 %2 %3 %4").arg(winId).arg(w).arg(h).arg(dpi));
    flushCtl();
    qInfo().noquote() << QStringLiteral("resizeWindow win=%1 %2x%3@%4").arg(winId).arg(w).arg(h).arg(dpi);
}

void DeviceSession::setParams(int winId, int kbps, int fps) {
    sendCtl(QStringLiteral("PARAM %1 %2 %3").arg(winId).arg(kbps).arg(fps));
    flushCtl();
    qInfo().noquote() << QStringLiteral("setParams win=%1 kbps=%2 fps=%3").arg(winId).arg(kbps).arg(fps);
}

// 物理面板灭/亮（scrcpy 同款语义）：只改面板电源，虚拟屏里的 App 照旧渲染出帧。
// 不能让主机自己做（adb shell 没有 SurfaceControl 反射入口），所以走设备侧服务。
void DeviceSession::setKeyMode(int winId, bool uhid) {
    sendCtl(QStringLiteral("KMODE %1 %2").arg(winId).arg(uhid ? 0 : 1));
    flushCtl();
}

void DeviceSession::setMouseMode(int winId, int mode) {
    // 0=触摸 1=注入鼠标 2=真鼠标(uhid)：与宿主 GuestWindow::MouseMode 同一套值。
    // 设备侧只在 2 时去建 UHID 鼠标；0/1 只是记下状态（MOUSE 命令按它选 source）。
    sendCtl(QStringLiteral("MMODE %1 %2").arg(winId).arg(mode));
    flushCtl();
    qInfo().noquote() << QStringLiteral("setMouseMode win=%1 mode=%2").arg(winId).arg(mode);
}

void DeviceSession::text(int winId, const QString &utf8) {
    const QByteArray b64 = utf8.toUtf8().toBase64();
    sendCtl(QStringLiteral("TEXT %1 %2").arg(winId).arg(QString::fromLatin1(b64)));
    flushCtl();
}

void DeviceSession::setScreenPower(bool on) {
    sendCtl(QStringLiteral("POWER %1").arg(on ? QStringLiteral("on") : QStringLiteral("off")));
    flushCtl();
    qInfo().noquote() << QStringLiteral("setScreenPower serial=%1 on=%2").arg(m_dev.serial).arg(on);
}

void DeviceSession::requestScreenPowerState() {
    sendCtl(QStringLiteral("POWERSTATE"));
    flushCtl();
}

void DeviceSession::relaunch(int winId) {
    if (WindowStream *ws = m_streams.value(winId)) {
        ws->waitingKey = true;      // 重启后是新的编码序列，等 IDR 再解
        ws->csd.clear();
    }
    sendCtl(QStringLiteral("LAUNCH %1").arg(winId));
    flushCtl();
    qInfo().noquote() << QStringLiteral("relaunch win=%1").arg(winId);
}

void DeviceSession::stopWindow(int winId) {
    sendCtl(QStringLiteral("STOP %1").arg(winId));
    flushCtl();
    if (WindowStream *ws = m_streams.take(winId)) {
        delete ws;
    }
}

void DeviceSession::stopAll() {
    if (m_stopAllSent) return;      // 退出路径会被调两次（aboutToQuit + 析构），只发一次
    m_stopAllSent = true;
    sendCtl(QStringLiteral("STOPALL"));
    flushCtl();
}

void DeviceSession::setDpi(int winId, int dpi) {
    sendCtl(QStringLiteral("DPI %1 %2").arg(winId).arg(dpi));
    flushCtl();
}

void DeviceSession::touch(int winId, int action, double x, double y, qint64 downTimeMs,
                          bool isMouse) {
    // 记下"这一次输入什么时候发出的"：第一帧回来时就能算出「输入 → 主机看到变化」。
    // 只在按下/滚动这类会改变画面的事件上打点（MOVE 连续发，打点会互相覆盖）。
    if (action == 0) markInput(winId);
    sendCtl(QStringLiteral("TOUCH %1 %2 %3 %4 %5 %6")
                    .arg(winId).arg(action).arg(int(x)).arg(int(y))
                    .arg(downTimeMs).arg(isMouse ? 1 : 0));
    flushCtl();
}

void DeviceSession::mouse(int winId, int action, double x, double y, int buttonState, int meta,
                          double vscroll, double hscroll, int actionButton) {
    if (action == 1 || action == 4) markInput(winId);   // 按下 / 滚轮
    QString cmd = QStringLiteral("MOUSE %1 %2 %3 %4 %5 %6 %7 %8")
                      .arg(winId).arg(action).arg(int(x)).arg(int(y))
                      .arg(buttonState).arg(meta).arg(vscroll).arg(hscroll);
    // actionButton 只在按下/抬起时补第十段（设备侧缺省就拿 buttonState 当它，兼容老主机）。
    if (actionButton >= 0) cmd += QStringLiteral(" %1").arg(actionButton);
    sendCtl(cmd);
    flushCtl();
}

void DeviceSession::mouseUhid(int winId, int buttons, int dx, int dy, double vwheel,
                              double hwheel) {
    // 按下/松手/滚轮会改变画面，记一笔“输入→首帧”的延迟；纯移动不打点（会互相覆盖）。
    if (buttons || vwheel != 0 || hwheel != 0) markInput(winId);
    // dx/dy 是主机像素增量（整数）；滚轮故意送三位小数，设备侧做残差累积。
    sendCtl(QStringLiteral("UMOUSE %1 %2 %3 %4 %5 %6")
                    .arg(winId).arg(buttons).arg(dx).arg(dy)
                    .arg(vwheel, 0, 'f', 3).arg(hwheel, 0, 'f', 3));
    flushCtl();
}

void DeviceSession::notif(int winId) {
    sendCtl(QStringLiteral("NOTIF %1").arg(winId));
    flushCtl();
    qInfo().noquote() << QStringLiteral("notif 展开通知栏 win=%1").arg(winId);
}

void DeviceSession::markInput(int winId) {
    WindowStream *ws = m_streams.value(winId);
    if (!ws) {
        ws = new WindowStream();
        m_streams.insert(winId, ws);
    }
    if (ws->inputNs == 0) ws->inputNs = monoNs();      // 保留最早的那次，避免被后续重复覆盖
}

void DeviceSession::key(int winId, int action, int keyCode, int meta, int repeat) {
    // repeat 永远是第五段（缺省 0）：设备侧按 KeyEvent(..., repeat, ...) 注入，
    // 老设备端把多出来的段忽略也能跑。
    sendCtl(QStringLiteral("KEY %1 %2 %3 %4 %5")
                    .arg(winId).arg(action).arg(keyCode).arg(meta).arg(repeat));
    flushCtl();
}

qint64 DeviceSession::frameArrivalNs(int winId) const {
    if (WindowStream *ws = m_streams.value(winId)) return ws->arrivalNs;
    return 0;
}

double DeviceSession::frameWireMs(int winId) const {
    if (WindowStream *ws = m_streams.value(winId)) return ws->wireMs;
    return -1;
}

QImage DeviceSession::frame(int winId) const {
    if (WindowStream *ws = m_streams.value(winId)) return ws->img;
    return {};
}

bool DeviceSession::hasFrame(int winId) const {
    WindowStream *ws = m_streams.value(winId);
    return ws && !ws->img.isNull();
}

int DeviceSession::frameWidth(int winId) const {
    WindowStream *ws = m_streams.value(winId);
    return ws ? ws->img.width() : 0;
}

int DeviceSession::frameHeight(int winId) const {
    WindowStream *ws = m_streams.value(winId);
    return ws ? ws->img.height() : 0;
}

double DeviceSession::lastFrameArrival(int winId) const {
    WindowStream *ws = m_streams.value(winId);
    return ws ? ws->arrivalMs : 0;
}

double DeviceSession::frameFps(int winId) const {
    const WindowStream *ws = m_streams.value(winId);
    if (!ws || ws->recentMs.size() < 2) return 0.0;
    const double span = ws->recentMs.last() - ws->recentMs.first();
    // 只有 2 帧时 span 可能只有几毫秒，(n-1)*1000/span 会算出上百甚至上千 fps（实测面板显示
    // 217fps）。样本太少或时间窗太短就按"还没测出来"处理，宁可不显示也不给假数字。
    if (ws->recentMs.size() < 5 || span < 120.0) return 0.0;
    return (ws->recentMs.size() - 1) * 1000.0 / span;
}

quint64 DeviceSession::frameCount(int winId) const {
    WindowStream *ws = m_streams.value(winId);
    return ws ? ws->frames : 0;
}

} // namespace ad