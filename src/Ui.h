// Ui —— 共享绘制工具（从 MacDesk 的 Ui.java 直译）。
//
// 为什么保留这套自绘工具而不是用 QWidget 控件树：
// 窗口 chrome、面板、任务栏都是"像素级定制 + 每帧动画"的东西，控件树的光栅化/布局会
// 带来额外开销与难以预测的层级问题；MacDesk 已经用 Canvas 走过的路在 QPainter 上几乎 1:1 可用。
#pragma once

#include <QColor>
#include <QFont>
#include <QPainter>
#include <QRectF>
#include <QString>

namespace ad {

// 颜色工具：与 Java 版 alpha()/mix() 语义一致，避免移植时颜色偏一点就整体变味。
inline QColor mix(QColor a, QColor b, double t) {
    t = qBound(0.0, t, 1.0);
    return QColor(int(a.red() + (b.red() - a.red()) * t),
                  int(a.green() + (b.green() - a.green()) * t),
                  int(a.blue() + (b.blue() - a.blue()) * t),
                  int(a.alpha() + (b.alpha() - a.alpha()) * t));
}

inline QColor withAlpha(QColor c, int alpha) {
    c.setAlpha(qBound(0, alpha, 255));
    return c;
}

class Ui {
public:
    // uiScale：Android 的 dp 在桌面端的等价物。默认 1.4 让 9dp 圆角 ≈ 13px，
    // 可用环境变量 ANDRODESK_UI_SCALE 覆盖（不同 DPI 的屏幕观感差异很大）。
    explicit Ui(double uiScale = 1.4);

    double scale() const { return m_scale; }
    void setScale(double s) { m_scale = s > 0.1 ? s : 1.0; }

    // dp → 像素。所有几何常量都必须过这里，否则换缩放就散架。
    double dp(double v) const { return v * m_scale; }

    // 竖向渐变：Android 端因为 HWUI 会把 shader 颜色二次转 sRGB→linear 而用"纯色分带"，
    // 桌面端 QPainter 的 QLinearGradient 行为正常，直接用它，省一层开销。
    void vGradient(QPainter &p, const QRectF &r, const QColor &c0, const QColor &c1) const;
    void vGradientRound(QPainter &p, const QRectF &r, double radius,
                        const QColor &c0, const QColor &c1) const;

    // 软阴影：多层叠加近似高斯（比 QGraphicsDropShadowEffect 快得多，且不受图层数限制）。
    void softShadow(QPainter &p, const QRectF &r, double radius,
                    double spreadDp, double dyDp, int alphaPerStep) const;

    void roundRect(QPainter &p, const QRectF &r, double radius, const QColor &c) const;
    void circle(QPainter &p, const QPointF &c, double radius, const QColor &col) const;

    // 文字：sizeSp 走 dp 缩放，字体族用系统 sans（对应 Android 的 sans-serif-medium）。
    void label(QPainter &p, const QString &s, double x, double baselineY, double sizeSp,
               const QColor &color, bool medium = false, Qt::Alignment align = Qt::AlignLeft) const;

    // 等宽字体（调试/徽标用）
    void mono(QPainter &p, const QString &s, double x, double baselineY, double sizeSp,
              const QColor &color, Qt::Alignment align = Qt::AlignLeft) const;

    QFont font(double sizeSp, bool medium) const;

private:
    double m_scale;
};

} // namespace ad