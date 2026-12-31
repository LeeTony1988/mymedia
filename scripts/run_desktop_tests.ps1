<#
.SYNOPSIS
    使用 CTest 导出的依赖环境运行 mymedia_tests（默认启用 Windows 真实桌面 + D3D11 RHI），或 D3D11Suite / UiSuite 门禁套件。
.DESCRIPTION
    自动从 CTest 的 --show-only=json-v1 读取 ENVIRONMENT_MODIFICATION 与 ENVIRONMENT，
    避免直接执行 mymedia_tests.exe 时因缺少 Qt 插件/DLL 路径而触发 0xC0000602 或找不到共享库。
#>
[CmdletBinding()]
param(
    [string]$BuildDir = "",
    [ValidateSet("Debug", "Release", "RelWithDebInfo", "MinSizeRel")]
    [string]$Config = "Debug",
    [string]$Filter = "",
    [ValidateSet("windows", "offscreen")]
    [string]$Platform = "windows",
    [ValidateSet("d3d11", "opengl", "null")]
    [string]$Backend = "d3d11",
    [switch]$D3D11Debug,
    [switch]$UiSuite,
    [switch]$D3D11Suite,
    [Parameter(ValueFromRemainingArguments = $true)]
    [string[]]$ExtraArgs
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

$repoRoot = Split-Path -Parent $PSScriptRoot

if ([string]::IsNullOrWhiteSpace($BuildDir)) {
    $preferred = Join-Path $repoRoot "build\mingw64-laptop"
    if (Test-Path (Join-Path $preferred "CTestTestfile.cmake")) {
        $BuildDir = $preferred
    } else {
        $candidate = Get-ChildItem -Path (Join-Path $repoRoot "build") -Directory -ErrorAction SilentlyContinue |
            Where-Object { Test-Path (Join-Path $_.FullName "CTestTestfile.cmake") } |
            Select-Object -First 1
        if ($candidate) {
            $BuildDir = $candidate.FullName
        }
    }
} elseif (-not [System.IO.Path]::IsPathRooted($BuildDir)) {
    $BuildDir = Join-Path $repoRoot $BuildDir
}

if ([string]::IsNullOrWhiteSpace($BuildDir) -or -not (Test-Path (Join-Path $BuildDir "CTestTestfile.cmake"))) {
    Write-Error "CTest build directory not found. Pass -BuildDir <path> after configuring CMake."
    exit 1
}

if ($D3D11Suite -or $UiSuite) {
    if (($D3D11Suite -and $UiSuite) -or $PSBoundParameters.ContainsKey("Filter") -or
        $PSBoundParameters.ContainsKey("Platform") -or $PSBoundParameters.ContainsKey("Backend")) {
        throw "Choose either -UiSuite or -D3D11Suite and omit -Filter, -Platform and -Backend."
    }
    if ($D3D11Debug) {
        $env:MYMEDIA_D3D11_DEBUG = "1"
    }
    $label = if ($D3D11Suite) { "d3d11" } else { "ui" }
    & ctest --test-dir $BuildDir -C $Config -L $label --output-on-failure --no-tests=error @ExtraArgs
    exit $LASTEXITCODE
}

$ctestJsonRaw = & ctest --test-dir $BuildDir -C $Config --show-only=json-v1
if ($LASTEXITCODE -ne 0) {
    Write-Error "Failed to query CTest metadata from $BuildDir ($Config)."
    exit $LASTEXITCODE
}

$ctestMeta = $ctestJsonRaw | ConvertFrom-Json
if (-not $ctestMeta.tests -or $ctestMeta.tests.Count -eq 0) {
    Write-Error "No CTest entries found in $BuildDir ($Config)."
    exit 1
}

# 优先选择包含 mymedia_tests 的测试项以复用完整运行时环境变量
$selectedTest = $ctestMeta.tests |
    Where-Object { $_.command -and ($_.command[0] -match "mymedia_tests") } |
    Select-Object -First 1
if (-not $selectedTest) {
    $selectedTest = $ctestMeta.tests[0]
}

$envModsProp = $selectedTest.properties | Where-Object { $_.name -eq "ENVIRONMENT_MODIFICATION" } | Select-Object -First 1
if ($envModsProp -and $envModsProp.value) {
    foreach ($entry in $envModsProp.value) {
        if ($entry -match "^([^=]+)=path_list_prepend:(.*)$") {
            $varName = $Matches[1]
            $prefix = $Matches[2]
            $current = [System.Environment]::GetEnvironmentVariable($varName)
            $updated = if ([string]::IsNullOrEmpty($current)) { $prefix } else { "$prefix;$current" }
            [System.Environment]::SetEnvironmentVariable($varName, $updated)
        } elseif ($entry -match "^([^=]+)=path_list_append:(.*)$") {
            $varName = $Matches[1]
            $suffix = $Matches[2]
            $current = [System.Environment]::GetEnvironmentVariable($varName)
            $updated = if ([string]::IsNullOrEmpty($current)) { $suffix } else { "$current;$suffix" }
            [System.Environment]::SetEnvironmentVariable($varName, $updated)
        } elseif ($entry -match "^([^=]+)=set:(.*)$") {
            [System.Environment]::SetEnvironmentVariable($Matches[1], $Matches[2])
        }
    }
}

$envProp = $selectedTest.properties | Where-Object { $_.name -eq "ENVIRONMENT" } | Select-Object -First 1
if ($envProp -and $envProp.value) {
    foreach ($entry in $envProp.value) {
        $parts = $entry -split "=", 2
        if ($parts.Count -eq 2) {
            [System.Environment]::SetEnvironmentVariable($parts[0], $parts[1])
        }
    }
}

$env:QT_QPA_PLATFORM = $Platform
$env:QSG_RHI_BACKEND = $Backend
if ($D3D11Debug) {
    $env:MYMEDIA_D3D11_DEBUG = "1"
}

$exeCandidates = @(
    (Join-Path $BuildDir "tests\$Config\mymedia_tests.exe"),
    (Join-Path $BuildDir "tests\mymedia_tests.exe")
)
$testExe = $exeCandidates | Where-Object { Test-Path $_ } | Select-Object -First 1
if (-not $testExe) {
    Write-Error "mymedia_tests.exe not found under $BuildDir (Config=$Config). Build the project first."
    exit 1
}

$gtestArgs = @()
if (-not [string]::IsNullOrWhiteSpace($Filter)) {
    $gtestArgs += "--gtest_filter=$Filter"
}
if ($ExtraArgs) {
    $gtestArgs += $ExtraArgs
}

& $testExe @gtestArgs
exit $LASTEXITCODE
