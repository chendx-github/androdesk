// StartMenu —— 开始菜单面板（对应 MacDesk 的开始菜单 + AppSearch）。
//
// 位置（用户确认的方案 C）：**贴着本机系统的开始菜单右侧弹**。
// 目前锚点在任务栏"开始"按钮上；拿到系统菜单的屏幕矩形后调用 setAnchor() 即可平移过去，
// 其余（搜索、列表、点击启动）完全不变。
//
// 输入用物理键盘：桌面端不需要像 Android 那样自绘软键盘，
// 但也因此要注意"焦点被 guest 抢走"的问题（Android 侧同款坑）。
#pragma once

#include "AppCatalog.h"
#include "Ui.h"

#include <QList>
#include <QRectF>
#include <QStringList>

namespace ad {

class StartMenu {
public:
    enum class Kind { None, Row, Tab, Search, Close, Screen, Refresh, Agent, Dismiss };
    struct Hit {
        Kind kind = Kind::None;
        int index = 0;
    };

    bool open = false;
    QString query;
    QString preedit;      // 输入法正在组字的内容（画在查询串后面，带下划线）
    // 用户点了搜索框、正在输入：只在绘制时用来"亮边框 + 画光标"。
    // 真正的键盘焦点在窗口上（窗口级），视图不参与，所以它只是个显示状态。
    bool focused = false;
    int tab = 0;
    int scroll = 0;       // 首个可见**行**（网格是行优先）
    int hover = -1;

    void setAll(const QList<CatalogEntry> *list) { m_all = list; }
    void setDevices(const QStringList &names) { m_devices = names; }
    // 「屏幕 开/关」开关：状态由 Shell 从设备侧读回来（dumpsys display 的 mScreenState）。
    // known=false 表示还没读到（刚启动/查询失败），画成灰色问号，别假装知道。
    void setScreenState(bool known, bool on) {
        m_screenKnown = known;
        m_screenOn = on;
    }
    bool screenKnown() const { return m_screenKnown; }
    bool screenOn() const { return m_screenOn; }
    QRectF screenChipRect() const { return m_screenChip; }
    QRectF refreshRect() const { return m_refresh; }
    QRectF agentChipRect() const { return m_agentChip; }
    // 「受控端」状态条：text 直接画出来（运行中 / 未启动·点击拉起 / 缺 dex / 无设备）
    // warn=true 表示需要注意（红色），点击 = 让 Shell 给每台设备重新下发受控端。
    // 鼠标压在哪枚图标上（只用于画高亮 + 页脚提示）
    void setHoverChip(Kind k) { m_hoverChip = k; }
    Kind hoverChip() const { return m_hoverChip; }
    void setAgentState(const QString &text, bool warn) {
        if (m_agentText == text && m_agentWarn == warn) return;
        m_agentText = text;
        m_agentWarn = warn;
    }
    void setAnchor(const QRectF &anchor) { m_anchor = anchor; }
    // 独立窗口模式下：面板就是整个窗口，不再算锚点偏移
    void setFillSurface(bool on) { m_fill = on; }

    void layout(const QSizeF &screen, const Ui &ui);
    void layoutIn(const QRectF &panel, const Ui &ui);
    void refresh(const Ui &ui);
    Hit hitTest(const QPointF &pt) const;
    bool wheelSteps(double steps);                 // true = 已消费（菜单打开了）
    void moveHover(int delta, const Ui &ui);
    const CatalogEntry *rowEntry(int row) const;
    int rowCount() const { return m_items.size(); }
    int columns() const { return m_cols; }
    int visibleRows() const { return m_visibleRows; }

    void draw(QPainter &p, const Ui &ui) const;

    QRectF panelRect() const { return m_rect; }
    QRectF searchRect() const { return m_search; }   // 输入法候选窗要贴在它这里

private:
    const QList<CatalogEntry> *m_all = nullptr;
    QStringList m_devices;
    QRectF m_anchor;
    bool m_fill = false;
    QRectF m_rect, m_search, m_close, m_screenChip, m_refresh, m_agentChip;
    QRectF m_searchHit;          // 搜索框的命中区（比视觉框四周外扩一点，见 layoutIn）
    QString m_agentText = QStringLiteral("受控端 ?");
    bool m_agentWarn = false;
    Kind m_hoverChip = Kind::None;
    QList<QRectF> m_tabs;
    bool m_screenKnown = false;
    bool m_screenOn = true;
    QList<QRectF> m_cells;        // 可见网格（行优先：idx = (scroll + r) * m_cols + c）
    QList<CatalogEntry> m_items;
    int m_visibleRows = 0;
    int m_cols = 1;
    void finishLayoutFrom(double top, const Ui &ui);
    double m_rowH = 0;            // 网格行高
    mutable int m_caretTick = 0;                   // 光标闪烁相位（由宿主每帧带一下）
public:
    void tickCaret(int tick) { m_caretTick = tick; }
};

} // namespace ad