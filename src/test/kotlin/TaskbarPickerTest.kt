import androidx.compose.runtime.Composable
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.ExperimentalComposeUiApi
import androidx.compose.ui.ImageComposeScene
import androidx.compose.ui.InternalComposeUiApi
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.input.key.Key
import androidx.compose.ui.input.key.KeyEvent
import androidx.compose.ui.input.key.KeyEventType
import androidx.compose.ui.input.pointer.PointerButton
import androidx.compose.ui.input.pointer.PointerEventType
import androidx.compose.ui.semantics.SemanticsActions
import androidx.compose.ui.semantics.SemanticsNode
import androidx.compose.ui.semantics.SemanticsOwner
import androidx.compose.ui.semantics.SemanticsProperties
import androidx.compose.ui.semantics.getAllSemanticsNodes
import androidx.compose.ui.semantics.getOrNull
import androidx.compose.ui.text.AnnotatedString
import androidx.compose.ui.text.TextLayoutResult
import com.lixing.components.LocalReducedMotion
import java.io.File
import java.nio.file.Files
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.put
import kotlin.test.Test
import kotlin.test.assertEquals
import kotlin.test.assertFalse
import kotlin.test.assertNotNull
import kotlin.test.assertTrue

@OptIn(ExperimentalComposeUiApi::class, InternalComposeUiApi::class)
class TaskbarPickerTest {
    private val appKey = "path:C:\\Apps\\Editor\\editor.exe"
    private val snapshot = Snapshot(
        status = "applied",
        appCount = 500,
        items = listOf(
            TaskbarItem("示例编辑器", appKey, appKey, "", 1, "editor", false),
        ),
        history = listOf(HistoryItem("示例播放器", "path:C:\\Apps\\player.exe", "", "", 1)),
        historyLoaded = true,
    )

    @Test
    fun supportTextFitsAndOpensFromBothModesAtMinimumSize() {
        for ((width, height) in listOf(560 to 500, 540 to 455)) {
            withPicker(width = width, height = height) {
                if (width == 560) frame("ordinary")
                assertStandardTopBarButtonHeights("批量选择")
                assertSingleLineSupport()
                click("支持开发")
                assertTrue(hasDescription("支付宝支持开发扫码"))
                click("微信")
                assertTrue(hasDescription("微信支持开发扫码"))
                if (width == 560) frame("support")
                escape()
                assertFalse(hasDescription("微信支持开发扫码"))

                click("批量选择")
                assertStandardTopBarButtonHeights("完成选择")
                assertSingleLineSupport()
                click("全选当前")
                assertTrue(hasText("已选 2 项"))
                if (width == 560) frame("batch")
                click("支持开发")
                assertTrue(hasDescription("支付宝支持开发扫码"))
                clickAt(Offset(35f, 250f)) // Outside the 400 dp drawer.
                assertFalse(hasDescription("支付宝支持开发扫码"))
                assertTrue(hasText("已选 2 项"))
                assertSingleLineSupport()
            }
        }
    }

    @Test
    fun cleanupConfirmsInlineAndSettingsUsesOneDrawer() {
        var removed: List<String> = emptyList()
        val autostartWrites = mutableListOf<Boolean>()
        val automaticUpdateWrites = mutableListOf<Boolean>()
        val defaultPolicyWrites = mutableListOf<Boolean>()
        withPicker(
            onRemoveApps = { removed = it },
            onAutostartChange = { autostartWrites += it },
            onSetAutomaticUpdate = { automaticUpdateWrites += it },
            onAutoNewChange = { defaultPolicyWrites += it },
        ) {
            click("设置")
            assertTrue(hasText("开机启动"))
            assertTrue(hasText("新应用默认策略"))
            clickRowTextSide("开机启动")
            assertEquals(listOf(true), autostartWrites)
            click("仅图标并叠放")
            assertEquals(listOf(true), defaultPolicyWrites)
            click("更新")
            assertTrue(hasText("当前版本"))
            assertTrue(hasText("已是最新版本。"))
            clickRowTextSide("自动安装已验证更新")
            assertEquals(listOf(true), automaticUpdateWrites)
            frame("updates")
            click("说明")
            assertTrue(hasText("它能做什么"))
            assertTrue(hasText("卸载与数据保留"))
            assertFalse(hasText("关闭窗口后仍在托盘运行，双击托盘图标即可打开。"))
            click("托盘与常驻运行")
            assertTrue(hasText("关闭窗口后仍在托盘运行，双击托盘图标即可打开。"))
            assertFalse(hasText("最多记录 500 个应用。确认清理后会移除所选应用的历史和规则。"))
            escape()

            click("批量选择")
            click("全选当前")
            click("请选择")
            click("清理历史和规则")
            click("清理 1 项")
            assertTrue(hasText("确认清理"))
            assertTrue(removed.isEmpty())
            click("取消")
            assertTrue(removed.isEmpty())
            click("清理 1 项")
            click("确认清理")
            assertEquals(listOf("path:C:\\Apps\\player.exe"), removed)
        }
    }

    @Test
    fun batchCheckboxIncludesTheRightSideOfTheRow() = withPicker {
        click("批量选择")
        clickSelectionRow("选择 示例编辑器", 0.92f)
        assertTrue(hasText("已选 1 项"))
        clickSelectionRow("选择 示例编辑器", 0.045f)
        assertTrue(hasText("已选 0 项"))
    }

    @Test
    fun searchAloneHasOnlyTheSearchClearAction() = withPicker {
        enterSearch("不存在的应用")
        assertTrue(hasText("清除"))
        assertFalse(hasText("重置筛选"))
        assertTrue(hasText("没有匹配的应用"))
        click("全部显示方式")
        click("仅图标")
        assertTrue(hasText("重置筛选"))
        click("重置筛选")
        assertFalse(hasText("重置筛选"))
        assertFalse(hasText("清除"))
    }

    @Test
    fun themePreferencesRoundTripAndImmediatelyChangeTheSupportDrawer() {
        val directory = Files.createTempDirectory("taskbar-theme-test-").toFile()
        try {
            val preference = directory.toPath().resolve("theme.dat")
            assertEquals(PickerTheme.SYSTEM, PickerTheme.read(preference))
            for (theme in PickerTheme.entries) {
                savePickerPreference(preference, theme.name)
                assertEquals(theme, PickerTheme.read(preference))
            }
            savePickerPreference(preference, "unrecognized-theme")
            assertEquals(PickerTheme.SYSTEM, PickerTheme.read(preference))
        } finally {
            directory.deleteRecursively()
        }

        withPicker {
            click("设置")
            click("深色")
            escape()
            click("支持开发")
            assertTrue(hasText("标准白底扫码"))
            clickRowTextSide("标准白底扫码")
            assertTrue(hasDescription("支付宝支持开发扫码"))
            escape()
            click("设置")
            click("浅色")
            escape()
            click("支持开发")
            assertFalse(hasText("标准白底扫码"))
        }
    }

    @Test
    fun rowDisplayAndBatchActionsKeepBridgeTargets() {
        val writes = mutableListOf<RuleWriteRequest>()
        withPicker(onWrite = { writes.add(it) }) {
            // The first matching trigger is the active app; the history section follows it.
            click("显示标签", first = true)
            click("仅图标")
            assertEquals(
                RuleWriteRequest(listOf(Change(appKey, appKey, appKey, hide = true)), batch = false),
                writes.single(),
            )
            click("批量选择")
            click("全选当前")
            click("请选择")
            click("设为显示标签")
            click("应用到 2 项")
            assertTrue(writes.last().batch)
            assertEquals(listOf("path:C:\\Apps\\player.exe", appKey).toSet(),
                writes.last().changes.map { it.key }.toSet())
            assertTrue(writes.last().changes.all { it.hide == false })
        }
    }

    private fun withPicker(
        width: Int = 560,
        height: Int = 500,
        onRemoveApps: (List<String>) -> Unit = {},
        onWrite: (RuleWriteRequest) -> Unit = {},
        onAutostartChange: (Boolean) -> Unit = {},
        onAutoNewChange: (Boolean) -> Unit = {},
        onSetAutomaticUpdate: (Boolean) -> Unit = {},
        actions: PickerSceneProbe.() -> Unit,
    ) {
        PickerSceneProbe(width, height) {
            CompositionLocalProvider(LocalReducedMotion provides true) {
                var theme by remember { mutableStateOf(PickerTheme.SYSTEM) }
                PickerScene(snapshot, theme = theme, onRemoveApps = onRemoveApps, onWrite = onWrite) {
                    TaskbarSettings(
                        AutostartState(AutostartState.Value.DISABLED), false, null, onAutostartChange,
                        false, false, null, onAutoNewChange, updateAvailable = false,
                        theme = theme, onThemeChange = { theme = it },
                    ) {
                        val updateState = buildJsonObject {
                            put("phase", "current")
                            put("checkedAt", "2026-11-28T16:00:00Z")
                        }
                        TaskbarUpdates(true, updateState, automatic = false, busy = false,
                            failure = null, onSetAutomatic = onSetAutomaticUpdate, onAction = {})
                    }
                }
            }
        }.use { probe ->
            probe.frame()
            probe.actions()
        }
    }

    private class PickerSceneProbe(
        private val width: Int,
        private val height: Int,
        content: @Composable () -> Unit,
    ) : AutoCloseable {
        private val scene = ImageComposeScene(width, height, content = content)
        private var now = 0L

        fun frame(name: String? = null) {
            now += 16
            scene.render(now * 1_000_000L).use { image ->
                assertEquals(width, image.width)
                assertEquals(height, image.height)
                if (name != null) {
                    val output = File("build/reports/taskbar-picker", "$name.png")
                    output.parentFile.mkdirs()
                    requireNotNull(image.encodeToData()).use { output.writeBytes(it.bytes) }
                }
            }
        }

        fun click(label: String, first: Boolean = false) {
            val matches = clickableNodes().filter { it.hasText(label) || it.hasDescription(label) }
            clickAt(assertNotNull(if (first) matches.firstOrNull() else matches.lastOrNull(),
                "No clickable label: $label").boundsInWindow.center)
        }

        fun clickRowTextSide(label: String) {
            val bounds = clickableNodes().single { it.hasText(label) }.boundsInWindow
            assertTrue(bounds.width > 280f, "Switch must span the settings column")
            clickAt(Offset(bounds.left + bounds.width * 0.2f, bounds.center.y))
        }

        fun clickSelectionRow(label: String, horizontalFraction: Float) {
            val bounds = clickableNodes().single { it.hasDescription(label) }.boundsInWindow
            assertTrue(bounds.width > width * 0.85f, "Checkbox must span the list row")
            clickAt(Offset(bounds.left + bounds.width * horizontalFraction, bounds.center.y))
        }

        fun enterSearch(text: String) {
            val search = nodes().mapNotNull { it.config.getOrNull(SemanticsActions.SetText)?.action }.single()
            assertTrue(search(AnnotatedString(text)))
            repeat(2) { frame() }
        }

        private fun clickableNodes() = nodes(merged = true).filter {
            it.config.getOrNull(SemanticsActions.OnClick) != null && !it.boundsInWindow.isEmpty
        }

        fun clickAt(point: Offset) {
            scene.sendPointerEvent(PointerEventType.Press, point, timeMillis = now + 1, button = PointerButton.Primary)
            scene.sendPointerEvent(PointerEventType.Release, point, timeMillis = now + 2, button = PointerButton.Primary)
            // One frame places the trigger; the next applies the choice layer's coordinates.
            repeat(2) { frame() }
        }

        fun escape() {
            // Move focus into the modal as a keyboard user would in this headless scene.
            scene.sendKeyEvent(KeyEvent(Key.Tab, KeyEventType.KeyDown))
            scene.sendKeyEvent(KeyEvent(Key.Tab, KeyEventType.KeyUp))
            frame()
            assertTrue(scene.sendKeyEvent(KeyEvent(Key.Escape, KeyEventType.KeyDown)), "Drawer did not handle Escape")
            scene.sendKeyEvent(KeyEvent(Key.Escape, KeyEventType.KeyUp))
            repeat(2) { frame() }
        }

        fun assertStandardTopBarButtonHeights(selectionLabel: String) {
            for (label in listOf(selectionLabel, "支持开发", "设置")) {
                val button = clickableNodes().single { it.hasText(label) }
                // ImageComposeScene uses density 1: the standard 44 dp is 44 pixels here.
                assertEquals(44f, button.boundsInWindow.height, "$label must use the standard top-bar height")
            }
        }

        fun assertSingleLineSupport() {
            val node = nodes().single { it.hasText("支持开发") }
            val bounds = node.boundsInWindow
            assertTrue(bounds.left >= 0 && bounds.right <= width && bounds.top >= 0 && bounds.bottom <= height)
            assertFalse(bounds.isEmpty)
            val layouts = mutableListOf<TextLayoutResult>()
            assertTrue(node.config.getOrNull(SemanticsActions.GetTextLayoutResult)?.action?.invoke(layouts) == true)
            val layout = layouts.single()
            assertEquals(1, layout.lineCount)
            assertFalse(layout.didOverflowHeight)
            assertFalse(layout.isLineEllipsized(0))
            assertEquals("支持开发", layout.layoutInput.text.text)
            assertEquals(4, layout.getLineEnd(0, visibleEnd = true))
            // Fractional glyph advances and the integer layout width may differ by one pixel.
            assertTrue(layout.getLineRight(0) <= bounds.width + 1f, "Support text exceeds its visible bounds")
        }

        fun hasText(label: String) = nodes().any { it.hasText(label) }
        fun hasDescription(label: String) = nodes().any { it.hasDescription(label) }

        private fun SemanticsNode.hasDescription(label: String) =
            config.getOrNull(SemanticsProperties.ContentDescription)?.contains(label) == true

        private fun SemanticsNode.hasText(label: String) =
            config.getOrNull(SemanticsProperties.Text)?.any { it.text == label } == true

        private fun nodes(merged: Boolean = false): List<SemanticsNode> {
            // ImageComposeScene routes input to its real canvas layers but has no public semantics accessor.
            // Keep the Compose 1.9.3 test-only bridge here, outside the production application.
            val delegate = scene.field("scene")!!
            val layers = delegate.field("layers") as List<*>
            val owners = listOf(delegate.field("mainOwner")!!) + layers.map { layer ->
                requireNotNull(layer).javaClass.getMethod("getOwner").apply { isAccessible = true }.invoke(layer)
            }
            return owners.flatMap { owner ->
                val semantics = owner.javaClass.getMethod("getSemanticsOwner").invoke(owner) as SemanticsOwner
                semantics.getAllSemanticsNodes(mergingEnabled = merged)
            }
        }

        private fun Any.field(name: String) = javaClass.getDeclaredField(name).apply { isAccessible = true }.get(this)

        override fun close() = scene.close()
    }
}
