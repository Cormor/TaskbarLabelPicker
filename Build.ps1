param([string]$Gradle = "gradle", [switch]$Offline)

$ErrorActionPreference = "Stop"
$components = $env:LIXING_TASKBAR_COMPONENTS
if ($components) {
    $components = (Resolve-Path -LiteralPath $components).Path
    if ((Get-Content -LiteralPath (Join-Path $components "build.gradle.kts") -Raw) -notmatch '(?m)^version\s*=\s*"0\.3\.0"\s*$') {
        throw "LixingComponents 0.3.0 is required. See installer/README.md."
    }
    $env:LIXING_TASKBAR_COMPONENTS = $components
} else {
    $jarPath = Join-Path $PSScriptRoot "libs/lixing-components-compose-jvm-0.3.0.jar"
    if (!(Test-Path -LiteralPath $jarPath -PathType Leaf)) {
        throw "LixingComponents 0.3.0 JVM JAR missing: $jarPath. See installer/README.md."
    }
}

$framework = Join-Path $env:WINDIR "Microsoft.NET\Framework64\v4.0.30319"
$cscArgs = @(
    "/nologo", "/target:winexe", "/platform:x64", "/utf8output",
    "/out:$PSScriptRoot/native\TaskbarBridge.exe",
    "/reference:$framework/WPF\UIAutomationClient.dll",
    "/reference:$framework/WPF\UIAutomationTypes.dll",
    "/reference:$framework/WPF\WindowsBase.dll",
    "$PSScriptRoot/installer\ProfileLocation.cs",
    "$PSScriptRoot/native\TaskbarBridge.cs",
    "$PSScriptRoot/native\TaskbarAutomationEvents.cs"
)
& (Join-Path $framework "csc.exe") @cscArgs
if ($LASTEXITCODE) { throw "Compiling TaskbarBridge.exe failed." }

$updateResources = Join-Path $PSScriptRoot "resources/windows-x64/update"
if (Test-Path -LiteralPath $updateResources -PathType Container) {
    Copy-Item -LiteralPath (Join-Path $PSScriptRoot "release-config.json") -Destination $updateResources
}

$gradleArgs = @("-p", $PSScriptRoot, "--no-daemon", "--console=plain", "createDistributable")
if ($Offline) { $gradleArgs += "--offline" }
& $Gradle @gradleArgs
if ($LASTEXITCODE) { throw "Building TaskbarLabelPicker failed." }
