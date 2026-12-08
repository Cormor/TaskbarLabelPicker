# 任务栏标签白名单

文档：[产品需求与设计](docs/requirements-and-design.md) · [托盘中文菜单与渲染](docs/tray-menu-rendering.md)

打开「任务栏标签」，在每个应用右侧选择 **显示标签** 或 **仅图标**，并可单独设置 **叠放**。

![Windows 任务栏中同时显示的应用图标与文字标签](docs/images/taskbar-icons-with-other-labels.png)

*部分应用仅显示图标，其他应用的标签仍同时显示。*

- **仅图标** 隐藏应用的按钮标签。每次开启仅图标都会打开叠放，随后可单独取消。关闭仅图标时，由这次操作自动打开且仍未手动调整的叠放会恢复原设置；手动打开的叠放继续保留。
- **叠放窗口** 将同一应用的多个窗口放在一个原生任务栏按钮里。窗口真的叠起来时，按钮会露出一层同应用图标；剩一个窗口后，露边随之消失。可单独显示标签或隐藏标签。
- 用名称或程序路径搜索，也可按显示方式和应用状态筛选。「未开启仅图标或叠放」包含叠放状态未知且未开启仅图标的应用。滚动时，列表顶部显示当前分类。
- 点击「批量选择」，逐项选中应用，或点「全选当前」。可统一切换仅图标和显示名称、叠放和分开窗口，也可在确认后清理历史和规则。更改筛选会清除批量选择。程序级规则可能同时影响同一程序的其他应用。
- 在「设置 → 常规」的「新应用默认策略」中选择「仅图标并叠放」后，首次出现在任务栏、且无历史与已有设置的应用会隐藏名称并叠放。默认保持原样。切回「保持原样」只停止后续自动设置，已生成的规则还可修改。
- 「其他已保存」列出已有设置但没有采集到历史的应用。「历史应用」按最后出现时间倒序排列，可给当前未显示的应用预设两项开关。托盘后台会继续根据 Windows 的任务栏事件记录应用。
- 应用历史和设置合计最多保留 500 个应用，超出时清理最久未打开的一项。手动清理后，仍在任务栏的应用离开后再次出现，才会重新记录。

配置器启动后先读取主屏和副屏任务栏的可见应用按钮，随后由任务栏和规则文件变化通知触发更新。每行显示应用图标和当前窗口标题，图标取自窗口或 Windows Shell。运行中的应用默认显示图标和名称，选择「仅图标」时隐藏名称。应用的叠放选择可覆盖 Windows 的全局合并设置，没单独选择叠放时沿用系统设置。合并或任务栏溢出时，列表取当前可见的应用按钮。通知区不参与配置。

### 叠放图标的对齐

把前后两张图标作为一组布局。仅图标按钮以原生悬停底板的实际中线为准，带名称的按钮以左侧图标槽为准。两张图在可用宽度内共同放大至多 6%，后图向右露出约 5–6 个物理像素并保留圆角。叠放时，底部运行指示条与双图共用中线，颜色和长短沿用原生焦点状态。用同 DPI、同窗口组截图检查有框悬停时的左右留白、叠层可辨性和静置时的位置。分开或只剩一个窗口时恢复单图。

## 安装和使用

- **原生单文件免安装版（< 1 MB，推荐）**：直接运行 `native-v2\build\TaskbarLabelPicker.exe`（约 650 KB），无需安装向导，不依赖 JVM/Compose 或外部 Windhawk 运行时。内嵌轻量任务栏 Hook DLL 与 WebView2 界面（复用 Windows 11 系统自带 WebView2 Runtime），支持 `--tray` 静默托盘启动与 `--open-without-activation` 无焦点打开；开机启动初始关闭，可在「设置 → 常规」中一键切换或清理启动项与运行缓存，删除单文件即可完成移除（规则与历史保留在 `%USERPROFILE%\.lixing\TaskbarLabelPicker`）。
- **旧版安装版**：双击 `TaskbarLabelPicker-<版本>-x64-Setup.exe` 安装到当前 Windows 用户。从开始菜单搜索「任务栏标签」打开配置器。安装包固定安装到当前用户的 `%LOCALAPPDATA%\Programs\TaskbarLabelPicker`，包含应用运行时和专用 Windhawk 后台。目标平台为 Windows 11 x64，本机实测 25H2（26200.7623）。
- 登录启动初始关闭。可在安装界面选择，也可在配置器的「设置 → 常规」中切换「开机启动」。配置器以当前运行目录与系统已安装应用登记一致为依据，并读回实际启动登记。开启后登录只启动到托盘，双击托盘图标或从开始菜单打开主窗口。
- 普通和批量选择模式的「支持开发」都可一步打开右侧抽屉，切换支付宝或微信；深色主题可选择「标准白底扫码」。「设置」在同一窗口打开抽屉，分为「常规」「更新」「说明」。「常规」可切换跟随系统、深色或浅色；「更新」可检查签名更新、查看变更并安装，自动安装默认关闭。按 Esc 或点击抽屉外即可返回列表。
- 右键托盘图标可查看状态、打开配置器或退出配置器。需要停用模块时，使用 Windows「设置 → 应用 → 已安装的应用 → 任务栏标签」卸载。
- 在相同用户下直接运行新版安装包可升级。设置与历史分别放在 `%USERPROFILE%\.lixing\TaskbarLabelPicker\rules.dat` 和同目录 `history`。首次启动时迁移旧版设置和历史，保留旧目录以供回退；升级和卸载保留现用目录。历史保存应用名称、图标、身份和最后打开时间。
- 若本机已运行其他 Windhawk 实例，关闭该实例后再从开始菜单启动。应用需要与当前 Windows 版本匹配的任务栏符号；首次启动时可能按需从 Microsoft 符号服务器获取。

## 构建

模块通过 Windhawk 自带编译器构建，安装包通过 [Windows 安装包](installer/README.md)中的 launcher、载荷生成脚本和 NSIS 定义生成。配置器使用 Windows x64 的 .NET Framework 4.x、JDK 21 和 Gradle 8.14.3。以 PowerShell 运行 `Build.ps1 -Gradle <gradle.bat 的路径>`，应用输出在 `build\compose\binaries\main\app\TaskbarLabelPicker`。默认直接消费随仓固定版本 JVM 工件 `libs/lixing-components-compose-jvm-0.3.0.jar`（构建前由 `verifyLixingCompose` 自动校验 SHA-256，不再需要 Android SDK 或跨仓源码目录；许可随附 `libs/LICENSE-LixingComponents.txt`）。日常联调组件源码时可用环境变量 `LIXING_TASKBAR_COMPONENTS` 指向本地 0.3.0 组件源码目录。运行 `gradle -p TaskbarLabelPicker compileKotlin test` 可离屏检查最小窗口的普通与批量布局、整行交互，无需启动配置器。

模块的 Windows 原生标签截获逻辑来自 [m417z 的 Taskbar Labels for Windows 11](https://github.com/ramensoftware/windhawk-mods/blob/5abbcc2ff02fe80a9b46afedbf3f6474f1169f65/mods/taskbar-labels.wh.cpp)，按 [GPL-3.0](mod/LICENSE) 提供。

## 许可

本项目的独立原创部分按 [非商业源码可见许可 1.0](LICENSE) 提供。Windhawk、派生任务栏模块和其他随包运行库保留各自许可，见 [第三方组件与声明](THIRD_PARTY_NOTICES.md)。

### 首次下载的版本核对

从本项目的 [GitHub Releases](https://github.com/Cormor/TaskbarLabelPicker/releases) 下载同一版本的安装包、`lixing-update-manifest.json` 和 `lixing-update-manifest.sig`。公开发行证书位于同一发布标签的源码归档 `vendor/lixing-update/release-certificate.cer`，从已信任的发布入口核对证书 SHA-256。

```text
18433D307B60C6962508C20E35E36206851BF69E2683A24FA43B2EC689AE69CA
```

已安装应用内的「设置 → 更新」会用此固定证书验证清单，并在安装前验证安装包。首次安装可在 Windows PowerShell 中运行：

```powershell
$expectedCertificate = '18433D307B60C6962508C20E35E36206851BF69E2683A24FA43B2EC689AE69CA'
if ((Get-FileHash .\release-certificate.cer).Hash -ne $expectedCertificate) { throw '证书指纹不匹配' }
$cert = [Security.Cryptography.X509Certificates.X509Certificate2]::new((Resolve-Path .\release-certificate.cer).Path)
$key = [Security.Cryptography.X509Certificates.RSACertificateExtensions]::GetRSAPublicKey($cert)
$bytes = [IO.File]::ReadAllBytes((Resolve-Path .\lixing-update-manifest.json).Path)
$signature = [IO.File]::ReadAllBytes((Resolve-Path .\lixing-update-manifest.sig).Path)
try {
    $verified = $key.VerifyData($bytes, $signature,
        [Security.Cryptography.HashAlgorithmName]::SHA256, [Security.Cryptography.RSASignaturePadding]::Pkcs1)
} finally { $key.Dispose() }
if (!$verified) { throw '发布清单签名不匹配' }
$manifest = [Text.Encoding]::UTF8.GetString($bytes) | ConvertFrom-Json
if ($manifest.appId -cne 'TaskbarLabelPicker' -or $manifest.repo -cne 'Cormor/TaskbarLabelPicker' -or
    $manifest.platform -cne 'win32' -or $manifest.arch -cne 'x64' -or $manifest.channel -cne 'stable') {
    throw '发布目标不匹配'
}
$setup = '.\TaskbarLabelPicker-0.1.12-x64-Setup.exe'
$item = @($manifest.artifacts | Where-Object { $_.kind -eq 'setup' -and $_.name -ceq (Split-Path -Leaf $setup) })
if ($manifest.version -cne '0.1.12' -or $item.Count -ne 1 -or
    (Get-Item $setup).Length -ne $item[0].size -or (Get-FileHash $setup).Hash -ine $item[0].sha256) {
    throw '安装包版本、大小或摘要不匹配'
}
'签名和安装包校验通过'
```

上面的发行证书用于验证应用发布清单。Windows 安装器的系统信任与 SmartScreen 评估由 Windows 独立决定。
