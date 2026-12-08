// LatencyStats —— 端到端延迟的分段计时器（只在 ANDRODESK_STATS=1 时工作）。
//
// 为什么要分段而不是只报一个总数：
//   「点击→看到画面」的 40ms 预算里，设备编码、adb 传输、主机解码、色彩转换、排版上屏
//   各自占比必须分开量，否则优化只能靠猜（本项目早期就吃过"凭感觉换方案"的亏）。
//
// 时间基准：
//   host   用 CLOCK_MONOTONIC（steady_clock），设备用 System.nanoTime()（同一类时钟），
//   两者起点不同，所以设备时间戳要先减去 DeviceSession 估出来的 clockOffset。
//
// 统计口径 p50/p95/max，每 2 秒打一行，便于 grep 与纵向对比（改前/改后同一断言）。
#pragma once

#include <QString>
#include <QVector>

namespace ad {

// 每个采样点的含义见 .cpp 里的 kNames
enum class Stage {
    Wire,      // 设备「发出这一帧」→ 主机收到字节（adb 传输段；编码侧在设备日志 devAge 里）
    Decode,    // 解码（ffmpeg send/receive + 色彩转换）
    Convert,   // 色彩转换单独计时（decode 里的一段）
    FrameAge,  // 帧到达 → 本窗口 paintEvent 结束（含事件循环/合成等待）
    Paint,     // paintEvent 自身耗时
    Input,     // 输入注入 → 首帧到达主机（不含主机合成/显示器扫描）
    Total,     // 设备发出 → paintEvent 结束（= Wire + FrameAge）；再加设备 devAge 才是全链路
    Count,
};

class LatencyStats {
public:
    static LatencyStats &instance();

    static bool enabledByEnv();
    void setEnabled(bool on) { m_on = on; }
    bool enabled() const { return m_on; }

    // ms 为负或非有限值时丢弃（例如 clockOffset 还没估出来）
    void add(Stage s, double ms);
    // 每 2s 打一次；没有新样本就什么都不打
    void tick();

    // 诊断：一次 clockOffset 估计的结果（只在变化明显时打）
    void noteClock(const QString &who, double offsetMs, double rttMs);

private:
    LatencyStats() = default;
    bool m_on = false;
    QVector<double> m_samples[int(Stage::Count)];
    quint64 m_seen[int(Stage::Count)] = {0};
    qint64 m_lastPrintMs = 0;
    bool m_printedClock = false;
    double m_clockOffsetMs = 0;
    double m_clockRttMs = 0;
};

inline LatencyStats &st() { return LatencyStats::instance(); }

} // namespace ad