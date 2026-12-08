#include "LatencyStats.h"

#include <QDebug>
#include <QElapsedTimer>

#include <algorithm>
#include <cmath>

namespace ad {

static const char *kNames[] = {"wire", "decode", "convert", "frame_age", "paint", "input",
                               "total"};

LatencyStats &LatencyStats::instance() {
    static LatencyStats s;
    return s;
}

bool LatencyStats::enabledByEnv() {
    const QByteArray v = qgetenv("ANDRODESK_STATS");
    return !v.isEmpty() && v != "0";
}

void LatencyStats::noteClock(const QString &who, double offsetMs, double rttMs) {
    // 每次重校都记下最新值（会随 RTT 变小而更准），stats 行里带着它便于判断数据可信度
    m_clockOffsetMs = offsetMs;
    m_clockRttMs = rttMs;
    if (!m_on) return;
    // 每次收敛到更小的 RTT 都值得记一笔：offset 的误差 ≈ RTT/2，多设备时要能分辨是谁的样本
    if (rttMs > m_clockRttMs && m_printedClock) return;
    m_printedClock = true;
    qInfo().noquote() << QStringLiteral("stats clock serial=%1 offset=%2ms rtt=%3ms")
                             .arg(who)
                             .arg(offsetMs, 0, 'f', 0).arg(rttMs, 0, 'f', 2);
}

void LatencyStats::add(Stage s, double ms) {
    if (!m_on) return;
    if (!std::isfinite(ms) || ms < -5000.0 || ms > 5000.0) return;   // 时钟没对齐时会有离谱值
    m_samples[int(s)].append(ms);
    ++m_seen[int(s)];
}

static void pct(const QVector<double> &sorted, double q, double *out) {
    if (sorted.isEmpty()) { *out = 0; return; }
    const int idx = std::min(int(sorted.size()) - 1, int(std::lround(q * (sorted.size() - 1))));
    *out = sorted[idx];
}

void LatencyStats::tick() {
    if (!m_on) return;
    static QElapsedTimer clock;
    if (!clock.isValid()) clock.start();
    if (clock.elapsed() - m_lastPrintMs < 2000) return;
    m_lastPrintMs = clock.elapsed();

    bool any = false;
    for (int i = 0; i < int(Stage::Count); ++i) {
        if (m_samples[i].isEmpty()) continue;
        any = true;
    }
    if (!any) return;

    QString line = QStringLiteral("stats clock=%1ms/%2ms")
                       .arg(m_clockOffsetMs, 0, 'f', 0).arg(m_clockRttMs, 0, 'f', 1);
    for (int i = 0; i < int(Stage::Count); ++i) {
        if (m_samples[i].isEmpty()) continue;
        QVector<double> v = m_samples[i];
        std::sort(v.begin(), v.end());
        double p50 = 0, p95 = 0;
        pct(v, 0.50, &p50);
        pct(v, 0.95, &p95);
        line += QStringLiteral(" %1[p50=%2 p95=%3 max=%4 n=%5]")
                    .arg(QLatin1String(kNames[i]))
                    .arg(p50, 0, 'f', 1).arg(p95, 0, 'f', 1)
                    .arg(v.last(), 0, 'f', 1).arg(m_samples[i].size());
        m_samples[i].clear();
    }
    qInfo().noquote() << line;
}

} // namespace ad