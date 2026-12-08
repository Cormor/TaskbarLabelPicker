import java.security.MessageDigest
import org.jetbrains.kotlin.gradle.dsl.JvmTarget

plugins {
    kotlin("jvm") version "2.2.21"
    kotlin("plugin.compose") version "2.2.21"
    id("org.jetbrains.compose") version "1.9.3"
}

version = "0.1.14"

val useLocalComposeSource = !System.getenv("LIXING_TASKBAR_COMPONENTS").isNullOrBlank()
val lixingComposeVersion = "0.3.0"
val lixingComposeSha256 = "66e9f24723ca2accc06dc68482b4a79f3127813dfed4e4244c8f30a0f27af6ec"
val lixingComposeJar = file("libs/lixing-components-compose-jvm-$lixingComposeVersion.jar")

val verifyLixingCompose = tasks.register("verifyLixingCompose") {
    onlyIf { !useLocalComposeSource }
    inputs.file(lixingComposeJar)
    inputs.property("expectedSha256", lixingComposeSha256)
    doLast {
        if (!lixingComposeJar.isFile) {
            throw GradleException("Missing LixingComponents $lixingComposeVersion JVM JAR: $lixingComposeJar")
        }
        val actual = MessageDigest.getInstance("SHA-256")
            .digest(lixingComposeJar.readBytes())
            .joinToString("") { "%02x".format(it) }
        if (actual != lixingComposeSha256) {
            throw GradleException("Unexpected LixingComponents $lixingComposeVersion JVM JAR SHA-256: $actual")
        }
    }
}
tasks.matching { it.name == "compileKotlin" }.configureEach {
    dependsOn(verifyLixingCompose)
}

val bundledUpdate = file("vendor/lixing-update/compose/src/main/kotlin")
val updateClientSources = if (bundledUpdate.isDirectory) bundledUpdate
    else file("../LixingComponents/update/compose/src/main/kotlin")

kotlin {
    sourceSets.main { kotlin.srcDir(updateClientSources) }
    compilerOptions.jvmTarget.set(JvmTarget.JVM_17)
}

java {
    sourceCompatibility = JavaVersion.VERSION_17
    targetCompatibility = JavaVersion.VERSION_17
}

dependencies {
    implementation(compose.desktop.currentOs)
    implementation("org.jetbrains.kotlinx:kotlinx-serialization-json:1.9.0")
    implementation("net.java.dev.jna:jna-platform:5.17.0")
    if (useLocalComposeSource) {
        implementation("com.lixing:lixing-components-compose:$lixingComposeVersion")
    } else {
        implementation(files(lixingComposeJar))
    }
    testImplementation(kotlin("test"))
}

tasks.test {
    systemProperty("java.awt.headless", "true")
}

tasks.processResources {
    from("release-config.json") { into("taskbar-label-picker") }
}

compose.desktop {
    application {
        mainClass = "TaskbarPickerKt"
        jvmArgs += listOf("-Xms16m", "-Xmx256m", "-XX:+UseSerialGC", "-XX:CICompilerCount=2")
        nativeDistributions {
            packageName = "TaskbarLabelPicker"
            modules("jdk.accessibility")
            appResourcesRootDir.set(layout.projectDirectory.dir("resources"))
            windows {
                iconFile.set(project.file("resources/windows-x64/taskbar-label-picker.ico"))
            }
        }
    }
}

tasks.register<Copy>("prepareBridge") {
    from("native/TaskbarBridge.exe")
    into("resources/windows-x64")
}

tasks.matching { it.name.startsWith("prepareAppResources") }.configureEach {
    dependsOn("prepareBridge")
}

tasks.matching { it.name == "createDistributable" }.configureEach {
    inputs.file("native/TaskbarBridge.exe")
}
