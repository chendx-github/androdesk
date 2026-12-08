# androdesk

把 **Android 设备上的 App** 通过 **USB + adb** 显示成 **PC 上的自绘窗口**：
一台手机上每个 App 跑在手机上自己的一块 TRUSTED 虚拟屏里，画面以 H.264 编码传到 PC，
PC 端用 C++/Qt 自己画窗口 chrome（圆角、阴影、边框、拖拽、缩放、挂起），鼠标键盘再注入回那块屏。

它是 **[MacDesk](https://github.com/chendx-github/macdesk)**（同一作者的另一项目：Android 上的自绘 macOS 风格桌面）的**桌面端移植**：

| | MacDesk（源） | androdesk（本项目） |
|---|---|---|
| 窗口管理/绘制 | Java + `Canvas` 自绘，跑在手机上 | C++/Qt6 + `QPainter` 自绘，跑在 PC 上 |
| 虚拟屏 | 手机上每窗口一块 VirtualDisplay | 一样（还是手机上），只是画面出口改成编码器 |
| 画面链路 | 进程内 Surface→TextureView 直连（回滚分支 JPEG） | 设备端 MediaCodec → H.264 → adb → ffmpeg 解码 → QImage |
| 输入 | 反射 `injectInputEvent` + `setDisplayId` | 同一手法（设备侧精简 server） |
| 特权 | Shizuku / priv-app / 平台签名 | **不需要**：`adb shell` 天生就是 uid 2000(shell) |
| 桌面 | 壁纸 + 桌面图标 + 任务栏 + 开始菜单 | **去掉桌面**：只有窗口层（任务栏/开始菜单在 P3） |
| 视频播放窗口 | 有（MediaCodec 直渲） | 无（不需要） |

---

## 1. 架构

```
┌── PC：androdesk (C++20 / Qt6) ─────────────────────────────────────────┐
│ Shell（无窗口）  会话 + 应用目录 + 窗口工厂 + 托盘                        │
│  ├ GuestWindow×N   每个 Android App 一个**独立顶层窗口**                  │
│  │    · 无边框 + ARGB 透明：圆角 9dp / 9 层软阴影 / 1px 边框 / 顶部把手   │
│  │    · 拖动与缩放交给系统 WM（startSystemMove / startSystemResize）      │
│  │    · 系统任务栏有自己的条目（标题=应用名，图标=Android 图标）           │
│  ├ StartMenuWindow 开始菜单也是**独立窗口**（失焦自动隐藏，SKIP_TASKBAR）  │
│  ├ DeviceSession×N 一台设备一个会话                                       │
│  └ H264Decoder     ffmpeg 解码 → QImage（零拷贝在本机不可行）    │
└────────┬───────────────────────────────────────────────────────────────┘
         │ USB / adb：本地端口 → 设备 27100
         │   · 控制连接（文本命令）      · 视频连接（按 winId 多路复用的 H.264）
         ▼
┌── Android 设备：androdesk-server（app_process，uid 2000）───────────────┐
│ Screen×N  MediaCodec(surface,H.264) + createVirtualDisplay(TRUSTED|…)    │
│ Inject    InputManagerGlobal.injectInputEvent + InputEvent.setDisplayId   │
└────────────────────────────────────────────────────────────────────────┘
```

**为什么要两条连接**：`am start` 这类命令在设备上要几百毫秒，如果视频帧排在它后面等发送，
画面就会整段卡住。控制与视频分开后互不阻塞。

**为什么必须 TRUSTED 虚拟屏**：Android 12+ 规定，非 TRUSTED 的虚拟屏承载别人的 Activity 时，
App 内部一 `startActivity(NEW_TASK)` 就被系统搬回主屏（"子页面逃逸"）。`ADD_TRUSTED_DISPLAY`
是 signature 级权限，只有 shell 有 —— 而 adb 给我们的正是 shell。

**为什么关窗=挂起而不是释放屏**：PUBLIC 虚拟屏被 `release()` 时，系统会把里面的 task 迁到默认屏，
表现就是"窗口里的 App 突然全屏跑到手机上"。所以关窗只挂起（编码器降到 5fps、帧丢弃、屏不释放），
只有"停止 App"才结束进程 + 释放屏。

---

## 2. 构建与运行

```bash
# PC 端（Qt6 + ffmpeg）
cmake -S . -B build && cmake --build build -j8

# 设备端服务（javac → d8 → push → setsid 拉起）
./tools/build-server.sh            # 只编译
./tools/build-server.sh run        # 推送并拉起（默认第一台设备）
./tools/build-server.sh kill       # 停掉设备上的服务

# 跑起来
./build/androdesk                          # 无边框全屏
./build/androdesk -w --dev <serial>        # 普通窗口 + 指定设备
./build/androdesk --pkg com.miui.video/.MainActivity
./build/androdesk --multi                  # 每台在线设备各开一个窗口（多设备验证）

# 自动化验证（不干扰桌面）
./build/androdesk -w --dev <serial> --shot-live 6          # 6 秒后存 /tmp/androdesk_live.png 并退出
./build/androdesk -w --dev <serial> --inject 360,420@6     # 6 秒后注入一次点击
python3 tools/probe-server.py <serial> <pkg> <activity> 8  # 不写 C++ 直接验设备端链路
./tools/gesture-test.py <serial> com.android.settings .Settings swipe
        # 手势回归：手势前后各解一帧，用 ffmpeg psnr 判"画面是否真的响应了"
        # mode: none(对照组) | tap | swipe | wheel | key | back
```

快捷键：`Ctrl+N` 开设置窗口 · `Ctrl+M` 在另一台设备上开 · `Ctrl+W` 挂起当前窗口 · `F11` 全屏切换 · `Ctrl+Q` 退出（会通知设备端回收）。

依赖：`qt6-base-dev`（Core/Gui/Widgets/Network）、`libavcodec/libavutil/libswscale` 开发包、`adb`、
Android SDK 的 `build-tools`（d8）与 `platforms/android-37/android.jar`。

---

## 3. 协议

连接后先发两行：`TOKEN <token>`、`ROLE ctl|vid`。

控制命令（文本行）：

```
OPEN <winId> <w> <h> <dpi> <pkg> <activity> <userId>
LAUNCH|RESUME|CLOSE <winId>          # CLOSE=挂起
STOP <winId> | STOPALL | LIST | PING | DPI <winId> <dpi>
TOUCH <winId> <0down|1move|2up> <x> <y> <downTime> <isMouse>
MULTI <winId> <act> <actionIndex> <downTime> <id:x:y> ...
MOUSE <winId> <0hover|1down|2up|3move|4scroll> <x> <y> <btnState> <meta> <vscroll> <hscroll>
KEY   <winId> <0down|1up> <keyCode> <meta>
POWER on|off                       → OK power on|off（仅“面板电源”，不动 Doze）
POWERSTATE                         → OK powerstate on|off|unknown
USERS                              → USER <id> <名字>… / END users <n>
APPS <user>                        → APPS <count> <user> / APP <pkg> <act> <b64label>… / END apps <user>
ICON <pkg> [size]                  → ICON <pkg> <b64png|->
```

> `APPS` 的回复里必须带 user：PC 会并发请求多个 user（主用户 + 分身），
> 靠"最后一次请求的是谁"来标记回复会串行错位（实测把 75 个主用户应用标成分身）。

视频帧（二进制，全大端）：

```
'V' | uint32 winId | uint32 flags | int64 ptsUs | uint32 len | payload
flags: 0=P 帧  1=IDR  2=CSD(SPS+PPS, Annex-B)
```

坐标一律是**那块虚拟屏的逻辑像素**；PC 端由 `MacWindow::texGeom` 的正/逆变换保证
"看到的"和"点到的"是同一个地方（源项目同款不变量）。

---

## 4. 当前状态

| 阶段 | 内容 | 状态 |
|---|---|---|
| P0 | Qt 骨架、自绘窗口 chrome、窗口栈/z-order、拖动/四角缩放/最大化、adb 桥 | ✅（后被 S1 取代形态） |
| P1 | 设备端精简 server、TRUSTED 虚拟屏、H.264 编码 + adb 传输、PC 解码上屏 | ✅ 真机 60.1fps，黑边 0 |
| P1.5 | 多设备分组（每设备独立会话/端口/窗口）、退出回收、断连宽限期 | ✅ 双设备同时出画面 |
| P2 | 输入：点击/拖动滚动/键盘/滚轮 + `MIN_HOLD` 补齐；PSNR 量化验证 | ✅（多指缩放待做） |
| P3 | App 列表/图标（设备侧 PackageManager + 磁盘缓存）、开始菜单（搜索 + 物理键盘 + 多设备标签） | ✅ |
| **S1/S2** | **形态纠正**：每个 App 一个独立顶层窗口、开始菜单独立窗口、任务栏交给系统 | ✅ 真机验证 |
| **P4** | 窗口标题栏三键 + 设置面板：**分辨率改档**（设备侧 `RESIZE`，VD resize + 重建编码器）、密度 dpi、显示（适应/铺满）、输入（触摸/鼠标）、**缩放比例**（步进 ±5%）、**画质**（省流/标准/高清 = 帧率+码率）、**方向**（竖屏/横屏）、操作（最大化/最小化/挂起/重启 App/停止 App）；每 App 档案持久化（W×H、dpi、显示模式、输入方式、缩放） | ✅ 真机验证（见下） |
| **几何模型** | **VD = 内容槽位 ÷ 缩放**（唯一公式）：拖窗口改分辨率、改缩放也改分辨率（窗口不动），两者是独立自由度；dpi 只按档案；显式改分辨率时缩放由槽位/VD 反推 | ✅ 见 §「几何语义」 |
| **默认档案** | 新 App = **1080×1920 @420dpi、缩放 50%**（`kVdW/kVdH/kVdDpi/kDefaultZoom`）；可用 `ANDRODESK_DEFAULT_VD="WxH@DPI"` 免重编译覆盖；用户调过的档案优先 | ✅ 真机：`openWindow 1080x1920@420` → 窗口 584×1041（装得下，缩放真 50%） |
| **P3.5** | **跟随本机系统开始菜单**（Cinnamon `org.Cinnamon.Eval` 拿权威开关状态 + 菜单几何，XInput2 做即时触发，像素对账仅作非 Cinnamon 兜底） | ✅ 4/4 轮开→弹/关→收，延迟 25–35ms |
| P5 | 音频（scrcpy 路线：`REMOTE_SUBMIX` → Opus → PC 播放） | ⏳ |
| **P6** | **延迟量化 + 压到 ≤40ms**：端到端分段计时（`--stats`，含设备侧 `devAge`、两端时钟对齐）、编码器 `operating-rate=240`（devAge 32→21ms）、VD 120Hz 与 VAAPI 零拷贝两次证伪（分段计时见「延迟」一栏） | ✅ 设备画面产生→主机画完 ≈30ms |

窗口操作与设置面板（真机 log 证据）：

```
openWindow win=1 720x1280@320 pkg=com.android.settings   ← 读了档案里的 dpi
guest 显示模式 win=1 cover=1                             ← 读了档案里的显示模式
点标题栏 □ ：guest 最大化 win=1 → 1920x1052（工作区）；再点 ⧉：guest 还原 win=1 → 518x886
点标题栏 — ：guest 最小化 win=1 → _NET_WM_STATE_HIDDEN
点标题栏 ✕ ：guest 关闭（挂起）win=1 → 窗口消失、进程与虚拟屏保留
点标题栏中间箭头：设置面板 open pos=1206,57 win=1 dpi=120
  密度 chip 320 → ctl -> DPI 1 320     （设备侧 virtual display resize，实时生效）
  显示模式 铺满 → guest 显示模式 cover=1
  两个改动都落盘：档案已保存 … dpi=320 cover=1
  停止 App → ctl -> STOP 1 → 窗口销毁（pidof com.android.settings rc=1）
标题栏让出的内容槽位与触摸换算一致：点内容正中 → ctl -> TOUCH 1 0 359 640

设置面板全套（真机 log）：

```
设置面板 open pos=1206,57 win=1 dpi=320
分辨率 1080×1440 → ctl -> RESIZE 1 1080 1440 320
                 设备：resize win=1 1080x1920@320 -> 1080x1440@320 / resize 完成
                 主机：CSD 变化（0B → 29B）→ 重建解码器 → h264 输出格式 1080x1440
方向 横屏         → resizeWindow win=1 802x470 → CSD 变化 → h264 输出格式 802x470
                    窗口按新比例×同缩放重算 846x551（内容铺满，无黑边）
画质 高清/省流    → setParams win=1 kbps=20000 fps=60 → 设备 params win=1 kbps=20000 fps=60
                    （编码器支持运行时改码率/帧率，不重建）
密度步进 +        → ctl -> DPI 1 330 / 340（每次 ±10dpi）
缩放 −            → guest 缩放不变量 win=1 → 45% → 几何 槽位=486x864 zoom=45% → VD=1080x1920
                    ★ 窗口尺寸**不变**，改的是虚拟屏分辨率（同窗口塞进更多 VD 像素）
1:1 内容像素      → 几何 win=1 槽位=470x802 zoom=100% → VD=470x802（1 个虚拟屏像素 == 1 个屏幕像素）
拖窗口边框        → 几何 win=1 槽位=853x817 zoom=76% → VD=1126x1078（缩放保持 76% 不变）
                    ★ 拖动改的是分辨率，不是缩放；且**不写档案**（档案只记用户主动设定）
缩放 100%（装不下）→ 出生时按 VD×缩放 定窗口，装不下就等比压回并如实记 eff=76%
密度 320          → ctl -> DPI 1 320
显示 铺满         → guest 显示模式 win=1 cover=1
输入 鼠标         → guest 输入方式 win=1 鼠标 → 点击注入 ctl -> TOUCH 1 0 308 612 0 1
重启 App          → relaunch win=1 → 设备 am start -W --display 1020 -n com.android.settings/.Settings
停止 App          → ctl -> STOP 1 → 窗口销毁（pidof 已无）
```

### 默认档案

```
新 App：虚拟屏 1080×1920 @420dpi，缩放 50%  ← 用户指定
        → 窗口内容 540×960（1080 高的桌面装得下，不会一开窗就被夹）
        实测：openWindow win=2 1080x1920@420
              guest 缩放 win=2 请求 50% → 实际 50%（VD 1080x1920 → 内容 540x960，窗口 584x1041）
              createDisplay id=2 display=730 1080x1920@420
覆盖：ANDRODESK_DEFAULT_VD="720x1280@120" ./build/androdesk
优先：用户调过的每 App 档案（实测微信按档案 848×1662@110 / 35% 打开）
```

### 几何语义（唯一公式：VD = 内容槽位 ÷ 缩放）

`GuestWindow.h` 里的定义就是判据：**100% = 1:1（VD 像素 == 窗口内容像素）；50% = 内容缩小一半，
同窗口能看到更多内容**。由此反推出唯一公式，窗口与虚拟屏各管一件事：

| 操作 | 改什么 | 日志 |
|---|---|---|
| 拖动窗口边框 / 最大化 | **虚拟屏分辨率**（缩放不变） | `几何 win=1 槽位=853x817 zoom=76% → VD=1126x1078@120（有效缩放 76%，缩放未变）` |
| 面板「缩放 ±」 | **虚拟屏分辨率**（窗口尺寸不变） | `guest 缩放不变量 win=1 → 80%` → `几何 槽位=540x968 zoom=80% → VD=674x1210` |
| 面板「分辨率改档」 | **虚拟屏分辨率**（钉死），缩放反推 | `resizeWindow win=1 900x1200@320` → `缩放 → 75%` |
| 面板「1:1」 | 缩放 = 100% → VD 变成内容区像素 | `几何 槽位=470x802 zoom=100% → VD=470x802` |
| 面板「密度 ±」 | 只改虚拟屏 dpi | `ctl -> DPI 1 220` → 设备 `dpi win=1 -> 220` |
| 面板「方向」 | 交换 VD 宽高，窗口按同一缩放重定 | `resizeWindow win=1 802x470` |

三条实现约束（踩过的坑）：
1. **拖窗口不写档案**：档案只记用户主动设定；拖动只是临时视口，写进去会导致"重启后窗口越用越怪"。
2. **去抖 150ms + 2% 容差**：拖动中每帧重建编码器又卡又浪费；出生时"先按档案定窗口再回调算分辨率"
   会有几像素取整差，容差吃掉，避免白重建一次。
3. **偶数化 + 128..4096 夹取**：H.264 要求偶数；太小 App 布局崩，太大超编码器上限。

标题栏热区划分（改过一版：用户反馈"点箭头/拖标题栏经常变成改窗口大小"）：

```
标题栏整条（26dp）  = 三键 / 中间箭头 / 拖动窗口      ← 永不缩放
顶边缩放            = 标题栏之上那条阴影留白（约 16dp）
左右边/底边/四角    = 可见矩形内 10dp 热区
实测：标题栏中部拖动 → 675,27 → 705,57（尺寸不变）
      顶边留白拖动   → guest 交给 WM 缩放 edge=1(Top) → 886 → 916（底边不动）
      右下角拖动     → 518×886 → 560×928
```
```

手势验证（PSNR 越低=画面变化越大；对照组 `none` 68.9dB 证明不是误报）：

```
kind=none  psnr=68.95  verdict ok=false     # 静置不误判
kind=tap   psnr=14.44  verdict ok=true  inject_cost=80ms
kind=swipe psnr=13.60  verdict ok=true  inject_cost=145ms   # 12 段 MOVE 序列
kind=wheel psnr=13.52  verdict ok=true                      # 滚轮
kind=key   psnr=14.65  verdict ok=true                      # DPAD/按键
```

跟随本机开始菜单（Cinnamon 18.x / 1920x1080 / 面板在底部，`--pkg none` 空桌面）：

```
Cinnamon 菜单探针可用（menu@cinnamon.org 已定位，几何 665x425@0,627）
跟随系统菜单：收到 super_released，立即对账
Cinnamon 菜单打开 665x425@0,627
跟随系统菜单：系统菜单=665x425@0,627 → 我们贴到 676,303
menu window open pos=676,303 apps=73 focus=0 active=0 follow=1    # 不抢焦点
Cinnamon 菜单关闭 665x425@0,627
menu window close reason=system-menu-closed
```

- 4 轮「Super 开 → Super 关」共 8 次翻转，开→弹 / 关→收 **4/4 全对**，几何每次都一致；
  面板上的菜单按钮点击也走通（`收到 menu_button_click`）。
- 打开延迟实测 **中位 27ms**（最小 25 / 最大 35，含 xdotool 与窗口 map）。
- 有实时 H.264 窗口在刷屏时同样 4/4 正确 —— 这正是像素方案的死区（旧实现在刷新区域会把
  采样带整条判成变化块，菜单矩形失真成 999x457）。
- 交互回归（4 个场景全过）：

```
A) Super 打开          → 我们贴到 676,308（focus=0 不抢焦点）
B) 鼠标停在菜单上 3s   → 无 close 日志（保留）
C) 单击一行            → 跟随：补放一次被系统菜单吞掉的点击 at 900,600
                         menu launch row=3 pkg=com.google.android.apps.bard
D) 点远处空白          → menu window close reason=system-menu-closed（两个一起收）
   鼠标移开不点        → menu window close reason=follow-idle（约 0.2–0.5s 后）
```

为什么不用窗口事件、也不用像素：Cinnamon 的菜单是 Muffin 里的 St actor，**不是 X 窗口**；
而像素对账只在背景静止时成立。最终走 `org.Cinnamon.Eval` 直接问菜单 applet 的 `menu.isOpen`
与 `actor` 几何 —— 这是唯一权威的答案。非 Cinnamon 桌面 Eval 失败则自动退回
「XInput2 旁听 Super + 采样带实心格对账」。

真实鼠标拖动（xdotool 驱动 PC 窗口，走的是和产品路径完全相同的分发链）：

```
guest 手势结束 win=1 held=655ms moves=14 at 255,187
ctl -> TOUCH 1 0 255 615 ...   # DOWN
ctl -> TOUCH 1 1 255 585 ...   ×14（16ms 节流）
ctl -> TOUCH 1 2 255 187 ...   # UP
```

实测证据（真机 realme RMX3841 / Android 16 / API 36，`<serial>`）：

```
openWindow win=1 720x1280@120 pkg=com.android.settings serial=<serial>
ctl <- OK open 1 display=893
h264 输出格式 720x1280 fmt=12
首个画面帧 win=1 vd=720x1280 slot=346x618 vdA=0.5625 slotA=0.5611 黑边=0px
win=1 ... 60.1fps · 累计199帧                          # 真实帧率
test inject win=1 at 360,420 cost=0ms                  # 注入
# 注入后设备侧：topResumedActivity 从 com.android.settings/.Settings
#              变成 com.oplus.wirelesssettings/...SettingsActivity（同一 task，仍在副屏）
退出：stopAppsOnDisplay display=913 pkgs=[com.android.settings, com.oplus.wirelesssettings]
      releaseDisplay win=1        # 主屏没有留下任何野窗口
```

### 键盘：uhid 真键盘（"外接键盘模式"，跟 scrcpy 的 `--keyboard=uhid` 一样）

**为什么不能用注入**：Android 判断"有没有外接键盘"看的是**输入设备列表**（InputReader 注册的设备），
不是按键事件的 source。用 `injectInputEvent(SOURCE_KEYBOARD)` 时系统始终认为"没有硬件键盘"，于是
① 输入法 `onEvaluateInputViewShown()` 返回 true → 弹全屏软键盘；② 输入法的硬件键盘模式
（只出候选条、Shift 切中英文）不会启用；③ 组合键行为与真键盘不一致。

**做法**（`server/.../Uhid.java`）：每块虚拟屏用 `/dev/uhid` 造一个真正的 HID 键盘设备
（`UHID_CREATE2` + boot keyboard 报告描述符，报文 8 字节：修饰键 + 保留 + 最多 6 键），
再用 `InputManager.addUniqueIdAssociationByPort(port, display.getUniqueId())` 把它**绑到这块屏**
（Android 15+ 才有这个接口；更低版本绑不上会串屏，所以直接不启用，退回注入）。
这样系统真的"看到"了一个外接键盘，三条症状自然消失。

实测（小米 2410DPN6CC / Android 17）：

```
AdbServer: uhid 键盘就绪 display=742 port=androdesk:26957:742
           uniqueId=virtual:com.android.shell,2000,androdesk1,731 name=androdesk kb1
$ adb shell dumpsys input | grep -A3 androdesk
  Device 219: androdesk kb1
    AssociatedDisplayUniqueIdByPort: virtual:com.android.shell,2000,androdesk1,731
    port: androdesk:26957:742  uniqueId: virtual:com.android.shell,2000,androdesk1,731
```

- 没 HID usage 的键（返回、音量）自动落回 `injectInputEvent`（`Uhid.hidUsage()` 返回 0）。
- 开关：`setprop debug.androdesk.uhid 0` 立刻退回注入方式（不用重编、不用重装）。
- 键位：主机侧 `Keys.cpp` 以 `Qt::Key` 为主做全表映射（字母/数字/符号/F1–F12/导航/修饰键），
  修饰键作为**独立按键事件**发出（输入法就是靠真实的 Shift 键事件切中英文）。
- 主机侧输入法（fcitx）的组字结果走 ctl `TEXT <winId> <b64utf8>`（scrcpy 同款
  `KeyCharacterMap.getEvents`）。**局限**：CJK 字符在 `VIRTUAL_KEYBOARD` 里没有映射，
  所以中文要靠设备侧输入法（IME 策略 LOCAL，候选条在窗口里可见）。

### 屏幕开关 + 全局快捷键（跟 scrcpy 对齐）

| 入口 | 行为 |
|---|---|
| `Alt+O` / `Alt+Shift+O` | 灭屏 / 亮屏（与 scrcpy 同一个键） |
| `Alt+F` | 当前窗口全屏切换（焦点在哪个 guest 就管哪个；焦点不在 guest 时用最近一个窗口） |
| 开始菜单 → 设备行右侧「屏幕 开/关」 | 显示**当前选中设备**的屏态，点一下翻转 |
| 托盘右键 → 设备屏幕：… | 同上，菜单未开时也能看/切 |

两个方向都必须用“scrcpy 语义”，否则会把画面弄死：

- **写：只能由设备侧服务反射 `SurfaceControl.setDisplayPowerMode`。**
  `input keyevent 223`（SLEEP）走 PowerManager，会把设备送进 Sleep/Doze，虚拟屏的合成也跟着停
  （画面卡死）；而 `setDisplayPowerMode` 只改面板电源，DisplayManager 侧仍是 ON，
  所以每块虚拟屏里的 App 照旧渲染出帧。token 取法按版本依次降级：
  `getBuiltInDisplay(int)` → `getInternalDisplayToken()` → `getPhysicalDisplayIds()+getPhysicalDisplayToken()`
  → `DisplayControl`（Android 14+ 把这些内部方法搬进了 system_server，用 scrcpy 同款的
  `ClassLoaderFactory` + `android_servers` 拿）；小米 HyperOS/A17 上前三种都已不存在。
- **读：以设备侧服务为准**（`POWERSTATE` 回 `on/off/unknown`）。
  为什么不信 `dumpsys`：面板被 `setDisplayPowerMode` 灭了之后，`dumpsys display` 的
  `mScreenState` 依旧是 `ON`（实测小米 A17），拿它当唯一依据会让开关“灭了又自己变回开”。
  服务回 `unknown`（从没设过）时才退回 `dumpsys`。
- 菜单**可见时**每 5s 回读一次，外部改状态（按手机电源键）也能跟上；状态未知画「屏幕 ?」，不猜。

开始菜单也从 430×520dp 缩到 **350×430dp**（行高 74dp / 图标 28dp / 字号 9.5），
设备行常驻（多设备时可点切换），页脚直接写明三个快捷键。

调试：不想敲快捷键时用 `./build/androdesk --screen off|on`（启动 3s 后执行一次）。

---

## 5. 已知问题 / 待办

- **解码仍落在内存缓冲（QImage）**：P6 实测主机侧 `decode=1.2ms + convert=0.5ms + paint=2.5ms`，
  而设备编码侧 `devAge=21ms` 才是大头；VAAPI→dmabuf→EGL 零拷贝在本机被驱动堵死
  （NVIDIA 的 VAAPI 不导出 surface，Intel 导出的 dmabuf 又跨不到 NVIDIA 的 GL），
  分段计时见「延迟」一栏。
- **pts 未参与时序**：解码按到达时间走，暂不做帧序判断。帧头的 pts 字段现在装的是
  「设备发出时刻（`System.nanoTime()/1000`）」，只用于统计 `wire` 一项。
- **挂起不淘汰**：挂起窗口会一直占着设备端编码器（已降到 5fps），还没做"最多 N 个、超出真销毁"。
- **PC 重启后不接管旧屏**：设备端有 15s 断连宽限期，但 PC 侧还没有窗口状态持久化 + `LIST` 重连接管。
- **横竖屏用"换分辨率"实现**：`cmd window user-rotation` 是反的 —— 分辨率换成横的再加 90° 旋转，
  应用会按"再转回来"的竖屏布局，画面歪着还被压扁（实测过，已放弃）。现在「方向」直接对调虚拟屏
  宽高、rotation 保持 0；设备侧只把 `getRotation()` 变化作为通知发给主机（`'R'` 包）。
- **输入只有单点**：拖动列表（MOVE 序列）、滚轮、键盘、双指缩放还没接。
- **任务栏图标"每个 App 一个" → 已用 S3 做到（一窗口一进程）**：Cinnamon 的 `ShellWindowTracker`
  在 wm_class 匹配不到 .desktop 时会退到 pid / client-leader，同进程窗口共享 pid →
  不管 WM_CLASS 怎么换都被并成一个 Shell.App（实测 `window:5630|n=2`）。所以现在控制进程
  **不再自己建窗口**：每个 App 由 `androdesk --window-role …` 打成一个独立子进程，
  各自一个 pid → 各自一个 Shell.App（实测 `window:2789 / 2790 / 2791`）。
  细节见架构一节：一窗口一进程让每个 App 在系统任务栏里有独立条目。
- **跟随态菜单的交互语义（已按需求调好）**：系统菜单开着时有全局 grab，落在我们菜单上的
  第一次点击会被它吃掉；现在的处理是
  ① 系统菜单关了**不立即**收我们的菜单 —— 只要鼠标在菜单上/附近（外扩 28dp）或最近 2.2s
     有过点击/滚轮/打字，就保留，等操作结束（看门狗 200ms，人走开且安静下来才收
     `follow-idle`）；
  ② 那次被吞掉的点击会被**补放**一次（同坐标），所以「单击一行就启动」这个手感是成立的
     （日志 `跟随：补放一次被系统菜单吞掉的点击 at x,y`）。
  ③ **滚轮和点击都从 XI2 raw 事件转发**（`rawWheel` / `rawClick`）。系统菜单开着时有全局
     pointer grab，落在我们菜单上的滚轮/点击根本到不了我们的窗口 —— 早期版本因此"菜单滚不动"，
     而"补放点击"又只按光标位置判断，导致**随便关一下系统菜单都会启动一行**。现在：
     滚轮由 raw 事件驱动我们自己的 `scrollBySteps()`（`menu scroll=14`）；
     点击必须是 raw 事件里真实发生过的左键按下才补放。
- **App 列表来自硬编码**：`pm list packages` + 图标拉取（含应用分身 `--user`）在 P3。
- 模拟器（Android 14）上编码器输出格式与真机不同（fmt=0 vs fmt=12），都走 sws 转换，暂时没问题。
