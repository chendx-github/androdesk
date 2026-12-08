#include "ProfileStore.h"

#include <QDebug>
#include <QElapsedTimer>
#include <QLockFile>
#include <QSettings>
#include <QThread>

namespace {

// 锁文件放在配置文件旁边（同目录 → 同机器同用户，跨进程可见）。
//
// ★ 名字绝不能叫 "<profiles.conf>.lock"：Qt 的 INI 后端（QConfFileSettingsPrivate）
//   **自己就用 fileName + ".lock" 做文件锁**。之前我们用了同名文件，于是在同一个进程里
//   演成自死锁：我们拿到锁 → 锁内构造 QSettings → QSettings::sync() 又去抢同一把锁 →
//   一直阻塞到它内部的超时（几十秒），UI 线程就卡死；其他进程的 tryLock(2000) 也全失败
//   （日志里的 `profile 锁获取失败（2s），仍然写入` 就是这么来的）。
//   改成独立名字后，两把锁互不干扰：外层串行化"读-改-写"，QSettings 内部那把保护文件本身。
QString lockPath() {
    const QSettings s(QStringLiteral("androdesk"), QStringLiteral("profiles"));
    return s.fileName() + QStringLiteral(".adwlock");
}

} // namespace

namespace ad::ps {

void setValues(const QHash<QString, QVariant> &values) {
    if (values.isEmpty()) return;

    QElapsedTimer timer;
    timer.start();

    QLockFile lock(lockPath());
    // stale 8s：抢不到锁多半是别的进程正在 sync（一次几毫秒）；只有进程崩在锁里才会留
    // 下陈旧锁，这时 8s 后自动接管是安全的。
    lock.setStaleLockTime(8000);
    // ★ 绝不阻塞 UI 线程：以前 tryLock(2000) 一失败就把调用方（往往是窗口的 UI 线程）
    //   按住 2 秒，连续几次就表现得像"程序卡死"。这里只做一次极短退让 + 陈旧锁清理。
    bool locked = lock.tryLock(0);
    if (!locked) {
        if (lock.error() == QLockFile::LockFailedError) lock.removeStaleLockFile();
        QThread::msleep(1);
        locked = lock.tryLock(20);
    }
    if (!locked) {
        // 宁可写（覆盖风险）也不要静默丢掉用户的设置；至少日志里能查到
        qWarning().noquote() << QStringLiteral("profile 锁获取失败（20ms），仍然写入 keys=%1")
                                    .arg(values.size());
    }
    {
        // QSettings 必须在锁内创建 + sync：它构造时读整个文件，sync 时整份写回，
        // 锁外做就等于用旧快照覆盖别人。
        QSettings st(QStringLiteral("androdesk"), QStringLiteral("profiles"));
        for (auto it = values.constBegin(); it != values.constEnd(); ++it) {
            st.setValue(it.key(), it.value());
        }
        st.sync();
    }
    if (locked) lock.unlock();
    // 只在异常慢的时候留日志：正常一次写是亚毫秒级，超过 50ms 说明 IO/锁出了问题
    const qint64 ms = timer.elapsed();
    if (ms > 50) {
        qWarning().noquote() << QStringLiteral("profile 写入偏慢 %1ms keys=%2 locked=%3")
                                    .arg(ms).arg(values.size()).arg(locked ? 1 : 0);
    }
}

void setValue(const QString &key, const QVariant &value) {
    QHash<QString, QVariant> one;
    one.insert(key, value);
    setValues(one);
}

} // namespace ad::ps