#include "Ui.h"

#include <QFontDatabase>
#include <QLinearGradient>
#include <QPainterPath>

namespace ad {

Ui::Ui(double uiScale) : m_scale(uiScale > 0.1 ? uiScale : 1.4) {}

QFont Ui::font(double sizeSp, bool medium) const {
    QFont f;
    // Android 侧用 "sans-serif-medium"；桌面端用权重表达，再退回系统默认族。
    f.setFamilies({"Noto Sans CJK SC", "Noto Sans", "DejaVu Sans", "sans-serif"});
    f.setPixelSize(qMax(6, int(std::lround(dp(sizeSp)))));
    f.setWeight(medium ? QFont::DemiBold : QFont::Normal);
    f.setHintingPreference(QFont::PreferFullHinting);
    return f;
}

void Ui::vGradient(QPainter &p, const QRectF &r, const QColor &c0, const QColor &c1) const {
    if (r.width() <= 0 || r.height() <= 0) return;
    QLinearGradient g(r.topLeft(), r.bottomLeft());
    g.setColorAt(0.0, c0);
    g.setColorAt(1.0, c1);
    p.fillRect(r, g);
}

void Ui::vGradientRound(QPainter &p, const QRectF &r, double radius,
                        const QColor &c0, const QColor &c1) const {
    if (r.width() <= 0 || r.height() <= 0) return;
    QPainterPath path;
    path.addRoundedRect(r, radius, radius);
    QLinearGradient g(r.topLeft(), r.bottomLeft());
    g.setColorAt(0.0, c0);
    g.setColorAt(1.0, c1);
    p.fillPath(path, g);
}

void Ui::softShadow(QPainter &p, const QRectF &r, double radius,
                    double spreadDp, double dyDp, int alphaPerStep) const {
    // 9 层，由外向内递减透明度叠加：比真正的高斯便宜，视觉上足够（MacDesk 同款参数）。
    const int steps = 9;
    QColor col(0, 0, 0, qBound(0, alphaPerStep, 255));
    p.setPen(Qt::NoPen);
    for (int i = steps; i >= 1; --i) {
        const double grow = dp(spreadDp) * i / steps;
        p.setBrush(col);
        const QRectF rr(r.left() - grow, r.top() - grow + dp(dyDp),
                        r.width() + 2 * grow, r.height() + 2 * grow);
        p.drawRoundedRect(rr, radius + grow, radius + grow);
    }
    p.setBrush(Qt::NoBrush);
}

void Ui::roundRect(QPainter &p, const QRectF &r, double radius, const QColor &c) const {
    p.setPen(Qt::NoPen);
    p.setBrush(c);
    p.drawRoundedRect(r, radius, radius);
    p.setBrush(Qt::NoBrush);
}

void Ui::circle(QPainter &p, const QPointF &c, double radius, const QColor &col) const {
    p.setPen(Qt::NoPen);
    p.setBrush(col);
    p.drawEllipse(c, radius, radius);
    p.setBrush(Qt::NoBrush);
}

void Ui::label(QPainter &p, const QString &s, double x, double baselineY, double sizeSp,
               const QColor &color, bool medium, Qt::Alignment align) const {
    if (s.isEmpty()) return;
    p.setFont(font(sizeSp, medium));
    p.setPen(color);
    int flags = Qt::AlignLeft;
    if (align & Qt::AlignHCenter) flags = Qt::AlignHCenter;
    else if (align & Qt::AlignRight) flags = Qt::AlignRight;
    // 用"以基线定位"的矩形：Qt 的 drawText(rect) 会按行居中，基线语义要靠 QFontMetrics 折算。
    const QFontMetricsF fm(p.font());
    const double w = fm.horizontalAdvance(s) + 4;
    QRectF box(x - w / 2.0, baselineY - fm.ascent(), w, fm.height());
    if (flags == Qt::AlignLeft) box.moveLeft(x);
    else if (flags == Qt::AlignRight) box.moveRight(x);
    p.drawText(box, int(flags | Qt::AlignVCenter), s);
}

void Ui::mono(QPainter &p, const QString &s, double x, double baselineY, double sizeSp,
              const QColor &color, Qt::Alignment align) const {
    if (s.isEmpty()) return;
    QFont f = font(sizeSp, false);
    f.setFamilies({"JetBrains Mono", "DejaVu Sans Mono", "monospace"});
    p.setFont(f);
    p.setPen(color);
    const QFontMetricsF fm(f);
    const double w = fm.horizontalAdvance(s) + 4;
    QRectF box(x - w / 2.0, baselineY - fm.ascent(), w, fm.height());
    if (align & Qt::AlignLeft) box.moveLeft(x);
    else if (align & Qt::AlignRight) box.moveRight(x);
    p.drawText(box, int(Qt::AlignHCenter | Qt::AlignVCenter), s);
}

} // namespace ad