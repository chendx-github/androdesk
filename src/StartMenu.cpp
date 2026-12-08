#include "StartMenu.h"
#include "AppSearch.h"

#include <QPainter>
#include <QPainterPath>
#include <algorithm>

namespace ad {

void StartMenu::layout(const QSizeF &screen, const Ui &ui) {
    if (m_fill) {
        layoutIn(QRectF(QPointF(0, 0), screen), ui);
        return;
    }
    const double w = std::min(ui.dp(350.0), screen.width() - ui.dp(24.0));
    const double h = std::min(ui.dp(430.0), screen.height() - ui.dp(80.0));
    // 默认贴在锚点（系统菜单/任务栏开始按钮）右侧、底对齐
    double x = m_anchor.isNull() ? ui.dp(12.0) : m_anchor.right() + ui.dp(8.0);
    if (x + w > screen.width() - ui.dp(12.0)) x = std::max(ui.dp(12.0), screen.width() - w - ui.dp(12.0));
    double y = (m_anchor.isNull() ? screen.height() - ui.dp(56.0) : m_anchor.bottom()) - h - ui.dp(6.0);
    y = std::max(ui.dp(12.0), y);
    layoutIn(QRectF(x, y, w, h), ui);
}

void StartMenu::layoutIn(const QRectF &panel, const Ui &ui) {
    m_rect = panel;
    const double pad = ui.dp(10.0);
    // ★ 2026-11-25 用户要求：**全部挤在一排**（含搜索框），能用图标的都用图标。
    //   一排： [搜索框 ……] [设备①][设备②] [⟳] [🖥屏幕] [⚙受控端] [×]
    //   搜索框占剩余宽度（下限 90dp），右侧按钮固定 22dp 见方、间距 4dp。
    const double rowH = ui.dp(34.0);   // 搜索框/按钮那一排。原先 26dp 太瘦，高频入口点不中（用户反馈）
    const double btn = ui.dp(24.0);
    const double gap = ui.dp(4.0);
    const double y = m_rect.top() + pad;
    const double by = y + (rowH - btn) / 2.0;

    double rx = m_rect.right() - pad;
    m_close = QRectF(rx - btn, by, btn, btn);
    rx -= btn + gap;
    m_agentChip = QRectF(rx - btn, by, btn, btn);
    rx -= btn + gap;
    m_screenChip = QRectF(rx - btn, by, btn, btn);
    rx -= btn + gap;
    m_refresh = QRectF(rx - btn, by, btn, btn);
    rx -= btn + gap;

    // 设备标签也图标化：一枚手机图标，数字表示第几台（多设备才画数字）
    const int nDev = int(m_devices.size());
    const double tabsW = nDev > 0 ? nDev * (btn + gap) - gap : 0.0;
    const double left = m_rect.left() + pad;
    const double searchRight = rx - (nDev > 0 ? tabsW + gap : 0.0);
    m_search = QRectF(left, y, std::max(ui.dp(90.0), searchRight - left), rowH);
    // 命中区比视觉框四周外扩（左/上/下 3dp、右 2dp）：搜索框是高频入口，
    // 差几像素点空就变成"没反应"。右扩 2dp 仍小于按钮间距 4dp，不会抢设备标签。
    m_searchHit = m_search.adjusted(-ui.dp(3.0), -ui.dp(3.0), ui.dp(2.0), ui.dp(3.0));
    m_tabs.clear();
    {
        double tx = m_search.right() + gap;
        for (int i = 0; i < nDev; ++i) {
            m_tabs.push_back(QRectF(tx, by, btn, btn));
            tx += btn + gap;
        }
    }
    const double top = m_search.bottom() + ui.dp(7.0);
    finishLayoutFrom(top, ui);
}

// 网格式（和原版一致）：行优先、等宽格子、图标在上文字在下。
// 列数按可用宽度算（每格至少 80dp），所以面板宽一点就自动多一列。
void StartMenu::finishLayoutFrom(double top, const Ui &ui) {
    const double listBottom = m_rect.bottom() - ui.dp(20.0);
    const double areaW = m_rect.width() - ui.dp(10.0);
    m_cols = std::max(1, int(areaW / ui.dp(80.0)));
    m_rowH = ui.dp(74.0);
    m_visibleRows = std::max(1, int((listBottom - top) / m_rowH));
    const double cellW = areaW / m_cols;
    m_cells.clear();
    for (int r = 0; r < m_visibleRows; ++r) {
        for (int c = 0; c < m_cols; ++c) {
            m_cells.push_back(QRectF(m_rect.left() + ui.dp(5.0) + c * cellW,
                                     top + r * m_rowH + ui.dp(2.0),
                                     cellW - ui.dp(5.0), m_rowH - ui.dp(4.0)));
        }
    }
}

void StartMenu::refresh(const Ui &ui) {
    // 设备列表会随插拔变化：tab 越界就回落到第一台，否则高亮会跑到不存在的标签上
    if (tab >= m_devices.size()) tab = 0;
    m_items.clear();
    if (m_all) {
        const QString q = query.trimmed();
        if (q.isEmpty()) {
            m_items = *m_all;
        } else {
            AppSearch::warm(*m_all);            // 首次查询时把拼音索引建起来（实测 75 个约 4ms）
            for (const CatalogEntry &ce : *m_all) {
                if (AppSearch::matches(ce, q)) m_items.push_back(ce);
            }
        }
    }
    const int maxRow = std::max(0, (int(m_items.size()) + m_cols - 1) / m_cols - m_visibleRows);
    scroll = std::clamp(scroll, 0, maxRow);
    hover = std::clamp(hover, -1, std::max(-1, int(m_items.size()) - 1));
    Q_UNUSED(ui);
}

StartMenu::Hit StartMenu::hitTest(const QPointF &pt) const {
    if (!open) return {};
    if (!m_rect.contains(pt)) return {Kind::Dismiss, 0};
    if (m_close.contains(pt)) return {Kind::Close, 0};
    if (m_agentChip.contains(pt)) return {Kind::Agent, 0};
    if (m_screenChip.contains(pt)) return {Kind::Screen, 0};
    if (m_refresh.contains(pt)) return {Kind::Refresh, 0};
    if (m_searchHit.contains(pt)) return {Kind::Search, 0};
    for (int i = 0; i < m_tabs.size(); ++i) {
        if (m_tabs[i].contains(pt)) return {Kind::Tab, i};
    }
    for (int i = 0; i < m_cells.size(); ++i) {
        if (m_cells[i].contains(pt)) {
            const int idx = (scroll + i / std::max(1, m_cols)) * std::max(1, m_cols)
                            + i % std::max(1, m_cols);
            if (idx < m_items.size()) return {Kind::Row, idx};
        }
    }
    return {Kind::None, 0};
}

bool StartMenu::wheelSteps(double steps) {
    if (!open || steps == 0) return false;
    const int delta = steps > 0 ? -1 : 1;       // 向上滚 = 看后面的行（Windows 习惯）
    const int maxRow = std::max(0, (int(m_items.size()) + m_cols - 1) / m_cols - m_visibleRows);
    scroll = std::clamp(scroll + delta, 0, maxRow);
    return true;
}

// 网格里的移动：delta 是"移动几个格子"。左右用 ±1、上下用 ±列数。
void StartMenu::moveHover(int delta, const Ui &ui) {
    Q_UNUSED(ui);
    if (m_items.isEmpty()) {
        hover = -1;
        return;
    }
    const int cols = std::max(1, m_cols);
    if (hover < 0) {
        hover = delta > 0 ? 0 : int(m_items.size()) - 1;
    } else if (std::abs(delta) == 1) {
        // 左右：不跨行，撞到行首/行尾就停在原地（文件管理器的常见手感）
        const int row = hover / cols, col = hover % cols;
        const int next = col + delta;
        if (next >= 0 && next < cols && row * cols + next < m_items.size()) hover = row * cols + next;
    } else {
        hover = std::clamp(hover + delta, 0, int(m_items.size()) - 1);
    }
    const int hoverRow = hover / cols;
    const int maxRow = std::max(0, (int(m_items.size()) + cols - 1) / cols - m_visibleRows);
    if (hoverRow < scroll) scroll = hoverRow;
    if (hoverRow >= scroll + m_visibleRows) scroll = hoverRow - m_visibleRows + 1;
    scroll = std::clamp(scroll, 0, maxRow);
}

const CatalogEntry *StartMenu::rowEntry(int row) const {
    if (row < 0 || row >= m_items.size()) return nullptr;
    return &m_items.at(row);
}

void StartMenu::draw(QPainter &p, const Ui &ui) const {
    if (!open || m_rect.isEmpty()) return;

    QPainterPath path;
    path.addRoundedRect(m_rect, ui.dp(10.0), ui.dp(10.0));
    ui.softShadow(p, m_rect, ui.dp(10.0), 10.0, 5.0, 13);
    p.setPen(Qt::NoPen);
    p.setBrush(QColor(0x14, 0x17, 0x1F, 0xF6));
    p.drawPath(path);
    p.setBrush(Qt::NoBrush);
    p.setPen(QPen(QColor(255, 255, 255, 0x1A), 1.0));
    p.drawPath(path);

    // ---- 单行头部（全部图标化）----
    auto chipBg = [&](const QRectF &r, bool hov, bool active, QColor tint) {
        QPainterPath cp;
        cp.addRoundedRect(r, ui.dp(6.0), ui.dp(6.0));
        p.setPen(Qt::NoPen);
        if (hov) p.setBrush(QColor(255, 255, 255, 0x1E));
        else if (active) p.setBrush(tint);
        else p.setBrush(QColor(255, 255, 255, 0x0A));
        p.drawPath(cp);
    };

    // 搜索框
    {
        QPainterPath sp;
        sp.addRoundedRect(m_search, ui.dp(7.0), ui.dp(7.0));
        p.setPen(Qt::NoPen);
        p.setBrush(QColor(255, 255, 255, focused ? 0x18 : 0x0E));
        p.drawPath(sp);
        p.setBrush(Qt::NoBrush);
        // 聚焦时边框变亮变粗：不靠这个就没人知道"现在已经能打字了"
        p.setPen(focused ? QPen(QColor(0x6F, 0xC2, 0xFF, 0xFF), 1.4)
                         : QPen(QColor(0x6F, 0xC2, 0xFF, 0x88), 1.0));
        p.drawPath(sp);
    }
    const QPointF sc = m_search.center();
    // 放大镜
    p.setBrush(Qt::NoBrush);
    p.setPen(QPen(QColor(255, 255, 255, 0x77), std::max(1.2, ui.dp(1.1))));
    {
        const double cx = m_search.left() + ui.dp(12.0);
        const double r = ui.dp(3.6);
        p.drawEllipse(QPointF(cx, sc.y() - ui.dp(1.0)), r, r);
        p.drawLine(QPointF(cx + r * 0.7, sc.y() + r * 0.7 - ui.dp(1.0)),
                   QPointF(cx + r * 1.7, sc.y() + r * 1.7 - ui.dp(1.0)));
    }
    const double textLeft = m_search.left() + ui.dp(21.0);
    if (query.isEmpty()) {
        // 空查询 + 已聚焦也要画光标：否则点进去之后画面一点变化都没有，
        // 用户根本分不清"到底进没进输入态"（反馈就是"很难点进去输入"）。
        ui.label(p, QStringLiteral("搜索应用"), textLeft + (focused ? ui.dp(6.0) : 0.0),
                 sc.y() + ui.dp(3.5), 9.5, QColor(255, 255, 255, focused ? 0x88 : 0x55));
        if (focused && (m_caretTick / 25) % 2 == 0) {
            p.setPen(QPen(QColor(0x6F, 0xC2, 0xFF), 1.4));
            p.drawLine(QPointF(textLeft, sc.y() - ui.dp(6.0)),
                       QPointF(textLeft, sc.y() + ui.dp(6.0)));
        }
    } else {
        ui.label(p, query, textLeft, sc.y() + ui.dp(3.5), 10.5, QColor(255, 255, 255, 0xEE), true);
        const QFontMetricsF fm(ui.font(10.5, true));
        double cx = textLeft + fm.horizontalAdvance(query) + 2;
        if (!preedit.isEmpty()) {
            ui.label(p, preedit, cx, sc.y() + ui.dp(3.5), 10.5, QColor(0x9F, 0xD2, 0xFF), false);
            const double pw = fm.horizontalAdvance(preedit);
            p.setPen(QPen(QColor(0x9F, 0xD2, 0xFF, 0xCC), 1.2));
            p.drawLine(QPointF(cx, sc.y() + ui.dp(6.0)), QPointF(cx + pw, sc.y() + ui.dp(6.0)));
            cx += pw;
        }
        if ((m_caretTick / 25) % 2 == 0) {
            p.setPen(QPen(QColor(0x6F, 0xC2, 0xFF), 1.4));
            p.drawLine(QPointF(cx, sc.y() - ui.dp(6.0)), QPointF(cx, sc.y() + ui.dp(6.0)));
        }
    }

    // 设备图标（手机轮廓；多设备时在机身里画序号）
    for (int i = 0; i < m_tabs.size(); ++i) {
        const QRectF &r = m_tabs[i];
        const bool on = (i == tab);
        const bool hov = (m_hoverChip == Kind::Tab && i == tab);
        chipBg(r, hov || (m_hoverChip == Kind::Tab && on), on, QColor(0x2E, 0x9B, 0xF0, 0x77));
        const QPointF c = r.center();
        const double pw = ui.dp(7.0), ph = ui.dp(12.0);
        QRectF body(c.x() - pw / 2, c.y() - ph / 2, pw, ph);
        p.setBrush(Qt::NoBrush);
        p.setPen(QPen(on ? QColor(255, 255, 255, 0xEE) : QColor(255, 255, 255, 0x77),
                      std::max(1.1, ui.dp(1.1))));
        p.drawRoundedRect(body, ui.dp(2.0), ui.dp(2.0));
        p.drawLine(QPointF(body.left() + ui.dp(1.6), body.bottom() - ui.dp(1.6)),
                   QPointF(body.right() - ui.dp(1.6), body.bottom() - ui.dp(1.6)));
        if (m_tabs.size() > 1) {
            ui.mono(p, QString::number(i + 1), body.center().x(), body.center().y() + ui.dp(2.6),
                    7.0, on ? QColor(255, 255, 255, 0xF2) : QColor(255, 255, 255, 0x88),
                    Qt::AlignHCenter);
        }
    }

    // 刷新（⟳）
    {
        const bool hov = (m_hoverChip == Kind::Refresh);
        chipBg(m_refresh, hov, false, QColor(0, 0, 0, 0));
        const QPointF c = m_refresh.center();
        const double r = ui.dp(4.6);
        p.setBrush(Qt::NoBrush);
        p.setPen(QPen(QColor(255, 255, 255, hov ? 0xDD : 0x88), std::max(1.2, ui.dp(1.2))));
        p.drawArc(QRectF(c.x() - r, c.y() - r, r * 2, r * 2), 60 * 16, 260 * 16);
        p.drawLine(QPointF(c.x() + r * 0.55, c.y() - r * 0.95),
                   QPointF(c.x() + r * 1.25, c.y() - r * 0.35));
        p.drawLine(QPointF(c.x() + r * 0.55, c.y() - r * 0.95),
                   QPointF(c.x() - r * 0.15, c.y() - r * 0.72));
    }

    // 屏幕开关（显示器图标）：绿=亮、红=灭（带斜杠）、灰=未知
    {
        const bool hov = (m_hoverChip == Kind::Screen);
        const QColor tint = !m_screenKnown ? QColor(0xFF, 0xFF, 0xFF, 0x66)
                                           : (m_screenOn ? QColor(0x9C, 0xF5, 0xC4)
                                                         : QColor(0xFF, 0xB4, 0xAB));
        chipBg(m_screenChip, hov, false, QColor(0, 0, 0, 0));
        const QPointF c = m_screenChip.center();
        const double w2 = ui.dp(11.0), h2 = ui.dp(8.0);
        QRectF scr(c.x() - w2 / 2, c.y() - h2 / 2 - ui.dp(1.0), w2, h2);
        p.setBrush(Qt::NoBrush);
        p.setPen(QPen(tint, std::max(1.2, ui.dp(1.2))));
        p.drawRoundedRect(scr, ui.dp(1.6), ui.dp(1.6));
        p.drawLine(QPointF(c.x(), scr.bottom()), QPointF(c.x(), scr.bottom() + ui.dp(2.4)));
        p.drawLine(QPointF(c.x() - ui.dp(3.0), scr.bottom() + ui.dp(2.4)),
                   QPointF(c.x() + ui.dp(3.0), scr.bottom() + ui.dp(2.4)));
        if (m_screenKnown && !m_screenOn) {
            // 灭：屏幕上划一道斜杠，比只换颜色更清楚
            p.setPen(QPen(tint, std::max(1.4, ui.dp(1.4))));
            p.drawLine(QPointF(scr.left() + ui.dp(1.5), scr.bottom() - ui.dp(1.5)),
                       QPointF(scr.right() - ui.dp(1.5), scr.top() + ui.dp(1.5)));
        }
    }

    // 受控端（服务器机箱 + 状态点）：绿=运行中、红=需要下发、灰=未知
    {
        const bool hov = (m_hoverChip == Kind::Agent);
        const QColor dot = m_agentWarn ? QColor(0xFF, 0xB4, 0xAB) : QColor(0x9C, 0xF5, 0xC4);
        chipBg(m_agentChip, hov, false, QColor(0, 0, 0, 0));
        const QPointF c = m_agentChip.center();
        const double w2 = ui.dp(11.0), h2 = ui.dp(10.0);
        QRectF box(c.x() - w2 / 2, c.y() - h2 / 2 + ui.dp(1.0), w2, h2);
        p.setBrush(Qt::NoBrush);
        p.setPen(QPen(QColor(255, 255, 255, hov ? 0xDD : 0x99), std::max(1.1, ui.dp(1.1))));
        p.drawRoundedRect(box, ui.dp(2.2), ui.dp(2.2));
        // 里面画一个终端提示符 `>_` → 一眼看出这是"设备上的进程/服务"，
        // 不会像文档、文件夹或机柜（那几种在缩到 22dp 时都糊成一个方块）。
        {
            const double cx = box.left() + ui.dp(2.2);
            const double cy = box.center().y() + ui.dp(0.6);
            const double s2 = ui.dp(1.5);
            p.drawLine(QPointF(cx, cy - s2), QPointF(cx + s2, cy));
            p.drawLine(QPointF(cx + s2, cy), QPointF(cx, cy + s2));
            p.drawLine(QPointF(cx + s2 + ui.dp(0.8), cy + s2),
                       QPointF(box.right() - ui.dp(1.8), cy + s2));
        }
        // 状态点（右上角，压住边框一点，像指示灯）
        p.setPen(Qt::NoPen);
        p.setBrush(dot);
        const double dr = ui.dp(2.6);
        p.drawEllipse(QPointF(box.right() - ui.dp(1.6), box.top() + ui.dp(1.6)), dr, dr);
    }

    // 关闭 X
    {
        const bool hov = (m_hoverChip == Kind::Close);
        chipBg(m_close, hov, false, QColor(0, 0, 0, 0));
        const QPointF c = m_close.center();
        const double a = ui.dp(3.6);
        p.setPen(QPen(QColor(255, 255, 255, hov ? 0xEE : 0xAA), std::max(1.2, ui.dp(1.2))));
        p.drawLine(c.x() - a, c.y() - a, c.x() + a, c.y() + a);
        p.drawLine(c.x() + a, c.y() - a, c.x() - a, c.y() + a);
    }

    // 网格瓦片（行优先：图标居中、下面两行文字）
    const int cols = std::max(1, m_cols);
    // 裁剪到列表区：否则最后一行若被"半格"计算到，会画到页脚上（实测底部露出半行图标）
    const QRectF gridClip(m_rect.left() + ui.dp(3.0),
                          m_cells.isEmpty() ? m_search.bottom() : m_cells.first().top() - ui.dp(2.0),
                          m_rect.width() - ui.dp(6.0),
                          (m_rect.bottom() - ui.dp(18.0))
                              - (m_cells.isEmpty() ? m_search.bottom()
                                                   : m_cells.first().top() - ui.dp(2.0)));
    p.save();
    p.setClipRect(gridClip);
    for (int i = 0; i < m_cells.size(); ++i) {
        const int idx = (scroll + i / cols) * cols + i % cols;
        if (idx >= m_items.size()) break;
        const CatalogEntry &ce = m_items.at(idx);
        const QRectF &r = m_cells[i];
        const bool hov = (hover == idx);

        QPainterPath tp;
        tp.addRoundedRect(r.adjusted(ui.dp(1.5), ui.dp(1.5), -ui.dp(1.5), -ui.dp(1.5)),
                          ui.dp(8.0), ui.dp(8.0));
        p.setPen(Qt::NoPen);
        p.setBrush(hov ? QColor(0x2E, 0x9B, 0xF0, 0x4A) : QColor(255, 255, 255, 0x08));
        p.drawPath(tp);

        const double isz = ui.dp(28.0);
        QRectF ir(r.center().x() - isz / 2, r.top() + ui.dp(8.0), isz, isz);
        if (!ce.icon.isNull()) {
            ce.icon.paint(&p, ir.toAlignedRect());
        } else {
            p.setPen(Qt::NoPen);
            p.setBrush(QColor(0x3A, 0x42, 0x52));
            p.drawRoundedRect(ir, ui.dp(7.0), ui.dp(7.0));
        }
        // 名称：**单行省略**（2026-11-25 用户要求"界面精简"）。
        // 旧的两行硬折会把 "WebView Browser Tester" 断成 "WebView Bro / wser Tester"，
        // 难看且难读；完整名称放在页脚（悬停时显示），要全名看那里即可。
        const QFontMetricsF fm(ui.font(9.5, true));
        const double maxW = r.width() - ui.dp(6.0);
        const QString line = fm.elidedText(ce.app.label, Qt::ElideRight, maxW);
        const double ty = ir.bottom() + ui.dp(13.0);
        ui.label(p, line, r.center().x(), ty, 9.5, QColor(255, 255, 255, 0xE6), hov,
                 Qt::AlignHCenter);
        // 分身标记
        if (ce.app.userId != 0) {
            ui.mono(p, QStringLiteral("分身%1").arg(ce.app.userId), r.center().x(),
                    ty + ui.dp(10.0), 7.5, QColor(0x6F, 0xC2, 0xFF, 0xAA), Qt::AlignHCenter);
        }
    }
    p.restore();

    // 滚动条（列表可滚时必须给视觉线索，否则用户以为只有这些应用）
    const int totalRows = (int(m_items.size()) + cols - 1) / cols;
    if (totalRows > m_visibleRows && m_visibleRows > 0) {
        const double trackH = m_visibleRows * m_rowH;
        const double top = m_cells.isEmpty() ? m_search.bottom() : m_cells.first().top();
        const double th = std::max(ui.dp(20.0), trackH * m_visibleRows / totalRows);
        const double maxTop = trackH - th;
        const double denom = std::max(1, totalRows - m_visibleRows);
        const double ty = top + maxTop * scroll / denom;
        QRectF track(m_rect.right() - ui.dp(8.0), top, ui.dp(3.0), trackH);
        p.setPen(Qt::NoPen);
        p.setBrush(QColor(255, 255, 255, 0x10));
        p.drawRoundedRect(track, ui.dp(2.0), ui.dp(2.0));
        p.setBrush(QColor(255, 255, 255, 0x55));
        p.drawRoundedRect(QRectF(track.left(), ty, track.width(), th), ui.dp(2.0), ui.dp(2.0));
    }

    // 页脚：左边「设备名 · 应用数」，右边「悬停说明」或快捷键提示。
    // 图标化之后每个按钮的含义只能靠悬停说明补回来（鼠标用户），所以这一行很重要。
    const QString devName = m_devices.size() > tab && tab >= 0 ? m_devices.at(tab) : QString();
    QString foot = devName.isEmpty() ? QString() : devName + QStringLiteral(" · ");
    foot += query.isEmpty()
                ? QStringLiteral("%1 个应用").arg(m_items.size())
                : QStringLiteral("匹配 %1 / %2").arg(m_items.size()).arg(m_all ? m_all->size() : 0);
    if (m_items.isEmpty()) foot += QStringLiteral("  ·  没有匹配");
    ui.mono(p, foot, m_rect.left() + ui.dp(12.0), m_rect.bottom() - ui.dp(7.0), 8.5,
            QColor(255, 255, 255, 0x66));

    QString hint;
    switch (m_hoverChip) {
    case Kind::Tab:
        hint = QStringLiteral("设备 %1：%2（点击切换）").arg(tab + 1).arg(devName);
        break;
    case Kind::Refresh:
        hint = QStringLiteral("重新读设备 / 应用 / 屏态");
        break;
    case Kind::Screen:
        hint = !m_screenKnown ? QStringLiteral("屏幕：状态未知（点击点亮）")
                              : (m_screenOn ? QStringLiteral("屏幕：开（点击灭屏）")
                                            : QStringLiteral("屏幕：关（点击亮屏）"));
        break;
    case Kind::Agent:
        hint = m_agentText + QStringLiteral("（点击重新下发）");
        break;
    case Kind::Close:
        hint = QStringLiteral("关闭菜单");
        break;
    default:
        if (hover >= 0 && hover < m_items.size()) {
            // 单行省略之后，完整名字只能在这里看到
            const CatalogEntry &ce = m_items.at(hover);
            hint = ce.app.label;
            if (ce.app.userId != 0) hint += QStringLiteral("（分身 %1）").arg(ce.app.userId);
            if (!ce.app.pkg.isEmpty()) hint += QStringLiteral("  ·  ") + ce.app.pkg;
        } else {
            hint = QStringLiteral("Alt+O 灭屏 · Alt+Shift+O 亮屏 · Alt+F 全屏");
        }
        break;
    }
    ui.mono(p, hint, m_rect.right() - ui.dp(12.0), m_rect.bottom() - ui.dp(7.0), 8.5,
            m_hoverChip == Kind::None ? QColor(255, 255, 255, 0x55)
                                     : QColor(0x9F, 0xD2, 0xFF, 0xCC),
            Qt::AlignRight);
}

} // namespace ad
