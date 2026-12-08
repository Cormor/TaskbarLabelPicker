pluginManagement {
    repositories {
        gradlePluginPortal()
        mavenCentral()
    }
}

dependencyResolutionManagement {
    repositories {
        mavenCentral()
        google {
            content { includeGroupByRegex("androidx[.].*") }
        }
    }
}

rootProject.name = "taskbar-label-picker"

// 公开源码仓默认直接消费随仓固定版本 JVM JAR（libs/lixing-components-compose-jvm-0.3.0.jar）。
// 仅在本机联调组件源码时通过环境变量 LIXING_TASKBAR_COMPONENTS 显式启用 includeBuild。
System.getenv("LIXING_TASKBAR_COMPONENTS")?.takeIf { it.isNotBlank() }?.let { sourcePath ->
    val components = file(sourcePath)
    require(components.resolve("build.gradle.kts").isFile) {
        "找不到砺行 Compose 组件源码：$components"
    }
    includeBuild(components)
}
