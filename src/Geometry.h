// Geometry —— 窗口几何与 chrome 常量（从 MacDesk 的 MacWindow 里抽出来的纯函数部分）。
//
// 为什么单独一个头：桌面端每个 App 是一个独立的顶层窗口（不再是宿主画布里的"假窗口"），
// 所以窗口栈/焦点/动画那一半交给系统 WM，只有"内容怎么摆在槽位里"这套几何必须保留 ——
// 它是"看到的"和"点到的"是同一个地方的唯一保证（texGeom 与 slotToGuest 必须互为正反）。
#pragma once

#include <QRectF>
#include <QPointF>

namespace ad {

// 与源项目一致的 chrome 常量（dp，实际像素由 Ui::dp 折算）
namespace chrome {
constexpr double radius = 9.0;        // 圆角
constexpr double borderWidth = 1.0;   // 1 物理像素边框
constexpr double handleW = 46.0;      // 顶部设置面板把手热区（标题栏正中那个箭头）
constexpr double handleH = 16.0;
constexpr double bandH = 18.0;        // 顶部拖拽带（标题栏存在时按标题栏算）
// 标题栏：最小化 / 最大化 / 关闭 三键 + 应用图标 + 标题。全屏时整条不画（省一条无关的亮线）。
constexpr double titleH = 26.0;
constexpr double titleBtnW = 26.0;
constexpr double titleIcon = 14.0;
constexpr double resizeEdge = 10.0;   // （旧）内缩型缩放热区宽度；现在热区改到阴影留白里，不再侵入内容区
constexpr double shadowMargin = 16.0; // 阴影留白：窗口比可见矩形大一圈（透明边距）
constexpr double shadowSpread = 12.0;
constexpr double shadowDy = 5.0;
constexpr int shadowAlpha = 11;
} // namespace chrome

// 纹理摆放：返回 {scale, offX, offY, visW, visH}
void texGeom(const QRectF &slot, int rot, int vw, int vh, bool cover, double out[5]);

// texGeom 的逆运算：窗口坐标 → **guest 逻辑坐标**（旋转后的 App 坐标系，不是 buffer 像素）。
// 为什么不是 buffer 像素：注入走 InputDispatcher，平台不对注入坐标做旋转变换（探针实测：
// 横屏下注入 (1000,200) → App 收到 (1000,200)）。落在黑边里返回 (-1,-1)。
QPointF slotToGuest(const QRectF &slot, int rot, int vw, int vh, bool cover, const QPointF &pt);

// slotToGuest 的正向（逻辑坐标 → 窗口坐标）。与 slotToGuest 互为反函数，
// 所以命中测试与绘制（paintEvent 的 p.rotate(90*rot)）用同一套变换。
QPointF guestToSlot(const QRectF &slot, int rot, int vw, int vh, bool cover, const QPointF &g);

// 自检：逻辑空间取 5 点 → 正向 → 逆回，返回最大误差（像素）。>1 就说明绘制与命中不再互逆。
double geometryRoundTripErrorPx(const QRectF &slot, int rot, int vw, int vh, bool cover);

// 可见矩形（去掉透明阴影边距）与内容槽位
QRectF visibleRect(const QRectF &windowRect, double margin);
QRectF contentSlot(const QRectF &visible);

double easeInOut(double t);

} // namespace ad