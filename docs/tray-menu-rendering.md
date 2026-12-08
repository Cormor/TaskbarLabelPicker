# 托盘中文菜单故障记录

Windows 11 25H2（26200.7623）上，配置器窗口能显示中文，但托盘右键菜单的中文命令和动态状态都显示成方框，阿拉伯数字和中点仍可见。同一应用的两个界面分别走 Compose 和 Java AWT 的原生菜单绘制路径，应分别验收。

| 实际验证 | 观察结果 | 证据 |
| --- | --- | --- |
| 原配置器托盘右键 | 固定菜单项与动态状态中的汉字均显示成方框。 | `old-tray-menu.png` |
| 直接使用 AWT `PopupMenu`，对每个 `MenuItem` 和菜单显式设为本机已有的 Microsoft YaHei UI | 正式包字节码包含显式字体配置，现场菜单仍显示方框。现有证据不足以把原因归为系统缺少字体，或判定 AWT 原生绘制最终选择了哪个字体。 | `awt-physical-font-still-missing.png` |
| 直接启动实际桥的 Unicode 菜单命令 | 固定命令和动态状态共三行，汉字、数字和中点均清晰可读。 | `native-tray-menu-direct.png`、`native-tray-menu-direct.log` |
| 从正式配置器的托盘图标右键打开 Unicode 菜单 | 「打开配置器」「已应用 · 12 项仅图标 · 5 项叠放」「退出」均清晰可读。 | `actual-tray-unicode-menu.png` |

原始证据位于本次交付工作区 `E:\AI\01a1df26-c03e-74b1-87ef-cdb87d5f08cb-taskbar-label-picker\evidence`。

配置器保留原托盘图标与状态点。右键时使用无控制台的桥进程，通过 Win32 Unicode `AppendMenuW` 填充实际菜单，由 `TrackPopupMenuEx` 在指针处显示。配置器只处理子进程返回的命令，菜单关闭后回收子进程。项目源目录中的实现位置为 `native/TaskbarBridge.cs` 和 `src/main/kotlin/TaskbarPicker.kt`。

复验应从正式启动入口打开实际托盘菜单，查看固定命令和动态状态中的文字，点击「打开配置器」确认回到同一实例。再次打开菜单后按 Esc，确认正常关闭。提示气泡走另一条显示路径，有对应变更时单独悬停确认。适用规范见 AI 工作目录内 `SoftwareCompany/standards/delivery.md` 的「程序基本规范」。
