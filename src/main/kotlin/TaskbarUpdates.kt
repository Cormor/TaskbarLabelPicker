import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.runtime.Composable
import androidx.compose.runtime.remember
import androidx.compose.ui.Modifier
import androidx.compose.ui.unit.dp
import com.lixing.components.ButtonVariant
import com.lixing.components.LixingButton
import com.lixing.components.LixingFacts
import com.lixing.components.LixingFactRow
import com.lixing.components.LixingStatus
import com.lixing.components.LixingSwitch
import com.lixing.components.LixingText
import com.lixing.components.LixingTextRole
import com.lixing.components.Tone
import com.lixing.update.LixingUpdater
import java.nio.file.Files
import java.nio.file.Path
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.booleanOrNull
import kotlinx.serialization.json.contentOrNull

internal fun JsonObject.text(key: String): String? = (get(key) as? JsonPrimitive)?.contentOrNull
internal fun JsonObject.flag(key: String): Boolean = (get(key) as? JsonPrimitive)?.booleanOrNull == true

internal fun availableUpdate(state: JsonObject): String? =
    if (state.flag("verified") && state.flag("available")) {
        (state["release"] as? JsonObject)?.text("version")
    } else null

internal fun packagedUpdaterFactory(): (() -> LixingUpdater)? {
    val resources = System.getProperty("compose.application.resources.dir") ?: return null
    val update = Path.of(resources, "update")
    val config = update.resolve("release-config.json")
    return if (Files.isRegularFile(config) && Files.isRegularFile(update.resolve("node.exe"))) {
        { LixingUpdater(update, config) }
    } else null
}

internal enum class UpdateAction(val label: String, val command: String) {
    CHECK("检查更新", "check"),
    DOWNLOAD_AND_INSTALL("下载并安装", "download"),
    INSTALL("安装并重启", "install"),
}

private fun builtVersion(): String? =
    UpdateAction::class.java.getResourceAsStream("/taskbar-label-picker/release-config.json")
        ?.bufferedReader(Charsets.UTF_8)?.use { reader ->
            (Json.parseToJsonElement(reader.readText()) as? JsonObject)?.text("currentVersion")
        }

@Composable
internal fun TaskbarUpdates(
    available: Boolean,
    state: JsonObject,
    automatic: Boolean,
    busy: Boolean,
    failure: String?,
    onSetAutomatic: (Boolean) -> Unit,
    onAction: (UpdateAction) -> Unit,
) {
    val phase = state.text("phase")
    val version = availableUpdate(state)
    val release = state["release"] as? JsonObject
    val receipt = state["installation"] as? JsonObject
    val build = remember { builtVersion() }
    val status = when (phase) {
        "checking" -> "正在检查更新…"
        "downloading" -> "正在下载已验证的更新…"
        "ready" -> "下载完成，可以安装。"
        "installing" -> "正在安装，配置器会重新启动。"
        "awaiting-restart" -> "正在等待新版本启动。"
        "current" -> "已是最新版本。"
        "available" -> if (version != null) "可更新到 $version。" else "未找到可验证的安装包。"
        else -> null
    }
    val latestError = failure ?: state.text("error") ?: state.text("trustError")
        ?: receipt?.takeIf { it.text("phase") == "error" }?.text("message")
    val action = when {
        phase == "ready" -> UpdateAction.INSTALL
        version != null && state.flag("canSetup") -> UpdateAction.DOWNLOAD_AND_INSTALL
        else -> UpdateAction.CHECK
    }
    Column(
        Modifier.fillMaxWidth(),
        verticalArrangement = Arrangement.spacedBy(12.dp),
    ) {
        LixingFacts {
            LixingFactRow("当前版本", state.text("currentVersion") ?: build ?: "—")
            LixingFactRow("检查状态", when {
                !available -> "未启用"
                latestError != null -> "遇到问题"
                phase == "checking" || (busy && status == null) -> "正在检查"
                state.text("checkedAt") != null -> "已检查"
                else -> "尚未检查"
            })
        }
        when {
            !available -> LixingStatus("正式安装版可检查并安装签名更新。", Tone.Info)
            latestError != null -> LixingStatus(latestError, Tone.Danger)
            status != null -> LixingStatus(status,
                if (phase == "current" || phase == "ready") Tone.Success else Tone.Info)
        }
        if (receipt?.text("phase") == "completed") {
            LixingStatus("最近更新 ${receipt.text("version").orEmpty()} 已完成。", Tone.Success)
        }
        if (available) {
            val enabled = !busy && phase != "awaiting-restart" && phase != "installing"
            LixingButton(action.label, { onAction(action) }, enabled = enabled, variant = ButtonVariant.Primary)
            if (action != UpdateAction.CHECK) {
                LixingButton("重新检查", { onAction(UpdateAction.CHECK) }, enabled = enabled,
                    variant = ButtonVariant.Default)
            }
            LixingSwitch("自动安装已验证更新", automatic, onSetAutomatic, enabled = enabled, fullWidth = true)
        }
        if (state.flag("verified")) {
            val notes = (release?.get("versionHistory") as? JsonArray).orEmpty().filterIsInstance<JsonObject>()
            for (entry in notes) {
                entry.text("version")?.let { LixingText(it, LixingTextRole.Title) }
                entry.text("notes")?.let { LixingText(it, LixingTextRole.Caption) }
            }
            if (notes.isEmpty() && version != null) {
                release?.text("notes")?.let { LixingText(it, LixingTextRole.Caption) }
            }
        }
    }
}
