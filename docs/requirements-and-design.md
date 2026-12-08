# 任务栏标签：产品需求与设计

## 来源和目标

Windows 的任务栏全局合并设置不能表达「常用应用仅图标，其他应用仍显示标签」。本项目沿用 Windhawk 的任务栏扩展方式，把标签与叠放变成逐应用可改的规则，并提供当前、历史与已保存应用的统一入口。砺行设计系统第二轮 Phase D 蓝图统一组件与交互，不改变原有应用身份、规则含义和保留策略。

## 主窗口与抽屉

- 单个「任务栏标签」窗口呈现搜索、显示方式与应用状态筛选、应用列表和批量操作。仅输入搜索词时用输入框旁的「清除」；任一下拉筛选非默认时才提供恢复所有筛选的「重置筛选」。列表保留当前任务栏、历史应用、其他已保存三类，滚动到下一类时替换吸顶分类。
- 「支持开发」和「设置」是两个独立的顶栏入口。公共 `LixingSupportButton` 与同排的「批量选择」（批量模式为「完成选择」）和「设置」统一使用 `44.dp` 标准高度。在最小 `560×500` 主窗口的普通、批量模式中，「支持开发」四字必须完整单行显示，点击一步打开同窗口的右侧抽屉。`LixingSupportDevelopment` 在同一张卡片中切换支付宝与微信，深色默认暗底反色，支持「标准白底扫码」。
- `LixingChoiceHost` 管理同窗口模态层，`LixingDrawer` 负责右侧抽屉及退场。Esc 或外点关闭，退场停止接收输入，焦点归还入口。设置按「常规」「更新」「说明」用 `LixingTabs` 分页；说明由 `LixingAccordion(singleExpand = true)` 管理，展开内容向可见区域滚动。

## 设置和批量操作

- 三态主题与两项新应用策略都是固定互斥选项，使用 `LixingSegments`。主题默认跟随系统；`theme.dat` 保存于用户配置目录，原子替换成功后立即驱动窗口的 `LixingTheme`，重启仍采用已保存值。缺失或无法识别时跟随系统；保存失败则保留原值并在设置里显示原因。主题与标签规则互不影响。
- 开机启动和自动安装已验证更新是独立的二值设置，以 `LixingSwitch(fullWidth = true)` 让标签及整行均可操作。读取中、不适用或写入忙时按各自业务状态禁用；开机启动只操作本应用的 Windows 登录登记，更新只处理经签名校验的版本。
- 批量模式下，可选应用整行是一个复选目标，应用名、空白和标记均可点选；同一行只有一个复选语义，以整行反馈悬停、按下及键盘焦点。不可选行与忙碌行不接受操作。全选仅作用于当前可选结果；筛选变化清除选中项。批量设定沿用单项规则，清理先列出范围再就地确认；程序级共用规则可能影响同一程序的其他应用。

## 轻量原生架构、数据与进程边界

- **单文件免安装交付（< 1 MB）**：应用以单个免安装可执行文件 `TaskbarLabelPicker.exe`（Windows 11 x64，体积严格控制在 1 MB 以内）交付，直接运行无需安装向导或外部运行时包，不再携带 JVM/Compose 运行时与完整 Windhawk 发行版。
- **自研轻量任务栏 Hook 引擎**：单文件内嵌轻量原生 C++ Hook DLL（基于 MinHook 与 Windows 原生 DbgHelp/WinHTTP 按需解析 `taskbar.dll` / `Taskbar.View.dll` 符号，并自适应探测跨 Windows 11 22H2/23H2/24H2/25H2 的 `TaskbarHost`、组集合偏移/步长及相邻 vtable 接口指针），首次解析后仅将所需符号偏移缓存到 `%USERPROFILE%\.lixing\TaskbarLabelPicker\symbols\`，不长期留存大体积 PDB；运行时同步等待旧版卸载完成后自动释放到 `%LOCALAPPDATA%\Lixing\TaskbarLabelPicker\runtime\` 并注入 `explorer.exe`。主程序同时通过 `TaskbarCreated`（经 UIPI 放行）与 `explorer.exe` 进程句柄阻塞等待（零轮询开销）在资源管理器重启后自动重注入恢复控制能力。当同一应用同时存在 `id:` 与 `path:` 规则时，Hook 与配置器统一遵循「命中开启即生效」原则：任意一项命中「仅图标」即隐藏标签，任意一项命中「叠放」即叠放；关闭时同步清理共享同一进程路径的关联规则。
- **按需加载 WebView2 界面与原生桥接**：主程序内置 `CUIAutomation8` + `CacheRequest`（含 `IsOffscreen` 过滤与 Win32 `EnumWindows` 保底）、`aliases.dat`（含 `window:<hwnd>` 组映射）、`PKEY_AppUserModel_ID` / `GetApplicationUserModelId`、`shell:AppsFolder` 图标提取、`AppDisplayName` 干净应用名与节流窗口事件跟踪；实时持久化大写 SHA-256 命名的 `history/*.entry`（自动合并清理旧版小写哈希重复文件），严格按最后出现时间由近到远倒序排列，支持 500 项自动淘汰、真删除历史文件、兼容原版 `auto-stack` 还原与「新应用默认策略（`auto-new`）」自动生效。内置固定证书公钥（CNG `BCryptVerifySignature`）检查远端签名清单并核对 SHA-256 实现单文件原地原子更新。常驻托盘时不创建 WebView2；仅在打开主窗口时调用 Windows 11 系统自带的 WebView2 Runtime 渲染界面（复用砺行设计系统样式与全部交互）。
- **数据兼容与移除**：规则 `rules.dat`、已应用确认 `applied.dat`、别名 `aliases.dat`、历史 `history/` 与主题 `theme.dat` 沿用 `%USERPROFILE%\.lixing\TaskbarLabelPicker`，与旧版无缝兼容。开机启动由主程序直接登记/清理当前可执行文件路径的 `HKCU\Software\Microsoft\Windows\CurrentVersion\Run`（带 `--tray` 参数，初始关闭）。退出配置器或移除单文件时，可经「设置 → 常规」关闭开机启动并清理运行态缓存；删除单文件即可完成移除，用户规则与历史默认保留。
- 主窗口关闭回到托盘。支持 `--tray`（静默常驻托盘）与 `--open-without-activation`（打开主窗口但不抢占前台焦点）。运行验收核对单文件体积（< 1 MB）、真实启动与托盘常驻、任务栏列表与规则生效、以及不抢占用户桌面焦点。
