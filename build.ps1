param(
    [string]$Port = "COM69",
    # 并行编译任务数。默认 2，不要用 ninja 的"按核心数自动"。
    # 本机 7.7 GB 物理内存 / 8 逻辑核心，引入 LVGL 后工程有 ~1900 个编译目标，
    # 其中 nvs_flash/mbedtls 的 C++ 单元单个就要 400~700 MB，
    # -j8 时提交内存（物理+页面文件）会被打穿，报 "cc1plus.exe: out of memory"。
    # 内存宽裕时可 -Jobs 4 加速。
    [int]$Jobs = 2,
    [switch]$Flash,
    [switch]$Monitor
)

$ErrorActionPreference = "Continue"

# 本机 PowerShell 执行策略是 Restricted，dot-source IDF 激活脚本会被拒。
# 这里对当前进程放开，不修改系统策略。
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force -ErrorAction SilentlyContinue

# The machine has 3 IDF installs (v5.5.5 / v6.0.2 / v6.1). Only this one has a
# matching python venv + riscv32-esp-elf toolchain that the board demos were built with.
$eimProfile = "C:\Espressif\tools\Microsoft.v6.1.PowerShell_profile.ps1"
if (-not (Test-Path $eimProfile)) {
    throw "ESP-IDF v6.1 activation script not found: $eimProfile"
}

Write-Host "[env] activating ESP-IDF v6.1 (IDF_PATH=D:\esp\.espressif\v6.1\esp-idf)" -ForegroundColor Cyan
. $eimProfile

# 组件缓存目录默认在 %LOCALAPPDATA%\Espressif\ComponentManager\Cache，路径本身就有 76 字符，
# esp_hosted 的 examples/power_save/host+cp/network_split__... 一叠下去会超过 Windows 的
# 260 字符上限（实测解压目标 265），zipfile 直接抛 FileNotFoundError。
# C:\idfc 是指向原缓存目录的 junction，既缩短前缀又不丢已下载组件；
# 这里显式设置是为了不依赖用户在终端里改过环境变量（setx 只对新进程生效）。
if (-not $env:IDF_COMPONENT_CACHE_PATH) {
    if (Test-Path "C:\idfc") {
        $env:IDF_COMPONENT_CACHE_PATH = "C:\idfc"
    } else {
        Write-Host "[env] 警告：C:\idfc 不存在，组件缓存将走默认长路径，esp_hosted 可能解压失败" -ForegroundColor Yellow
    }
}
if ($env:IDF_COMPONENT_CACHE_PATH) {
    Write-Host "[env] IDF_COMPONENT_CACHE_PATH=$env:IDF_COMPONENT_CACHE_PATH" -ForegroundColor Cyan
}

Set-Location -Path $PSScriptRoot

# Windows PowerShell 5.1 会把原生命令写到 stderr 的普通日志（Kconfig NOTE 等）
# 当成 ErrorRecord；配合 ErrorActionPreference=Stop 会让整个脚本误报退出。
# 这里统一用 Continue，并显式检查 $LASTEXITCODE。
function Invoke-Idf {
    param([string[]]$IdfArgs)
    $prev = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    & idf.py @IdfArgs 2>&1 | ForEach-Object { Write-Host $_ }
    $code = $LASTEXITCODE
    $ErrorActionPreference = $prev
    return $code
}

# ---- 固定使用 ESP-IDF 自带 ninja，避免“每次点编译都全量重编” ------------------
# 本机有两套 ninja：
#   - VS Code ESP-IDF 插件 / idf.py 激活环境 PATH 里：C:/Espressif/tools/ninja/1.12.1
#     （写 build/.ninja_log v6），插件点“编译”实际用的就是这一套；
#   - Git Bash / 系统 PATH 里：D:/msys64/ucrt64/bin/ninja 1.13.2（写 v7）。
# 两版互相读到对方的 .ninja_log 会报
#   "ninja: warning: build log version is too new/old; starting over"
# 然后 ninja 丢掉全部历史记录，把 2000+ 个目标全部当成脏的重新编译（插件点一次
# 编译要全量 15 分钟，2026-12-18 现场）。
# 插件那边不方便改，所以这里统一跟随插件：固定用 ESP-IDF 的 1.12.1，并把
# CMakeCache 的 CMAKE_MAKE_PROGRAM 同步过去，脚本手动编译和插件点编译才不会再打架。
$idfNinja = "C:/Espressif/tools/ninja/1.12.1/ninja.exe"
$msysNinja = $null
foreach ($cand in @("D:/msys64/ucrt64/bin/ninja.exe", "C:/msys64/ucrt64/bin/ninja.exe")) {
    if (Test-Path $cand) { $msysNinja = $cand; break }
}
$ninjaExe = $null
if (Test-Path $idfNinja) {
    $ninjaExe = $idfNinja
} elseif ($msysNinja) {
    $ninjaExe = $msysNinja
    Write-Host "[ninja] 未找到 ESP-IDF ninja，退回 MSYS ninja（注意：插件点编译仍会用 1.12.1）" -ForegroundColor Yellow
}
if (-not $ninjaExe) {
    $cmd = Get-Command ninja -ErrorAction SilentlyContinue
    if ($cmd) { $ninjaExe = $cmd.Source }
}
if (-not $ninjaExe) { throw "ninja not found (请确认 ESP-IDF 或 MSYS 环境已安装 ninja)" }
Write-Host "[ninja] $ninjaExe" -ForegroundColor Cyan

# set-target wipes sdkconfig and build/, so only run it when the target is wrong.
$target = $null
if (Test-Path "sdkconfig") {
    $hit = Select-String -Path "sdkconfig" -Pattern '^CONFIG_IDF_TARGET="(.+)"' | Select-Object -First 1
    if ($hit) { $target = $hit.Matches[0].Groups[1].Value }
}

# 检查 CMakeCache 里的 make program 是否和选定的 ninja 一致
$needReconfig = $false
if (Test-Path "build\CMakeCache.txt") {
    $hitN = Select-String -Path "build\CMakeCache.txt" -Pattern '^CMAKE_MAKE_PROGRAM:[A-Z]+=(.+)$' | Select-Object -First 1
    if ($hitN) {
        $cachedNinja = $hitN.Matches[0].Groups[1].Value.Trim()
        if ($cachedNinja -ne $ninjaExe) {
            Write-Host "[ninja] build cache 里的 CMAKE_MAKE_PROGRAM='$cachedNinja' -> 同步为 '$ninjaExe'" -ForegroundColor Yellow
            $needReconfig = $true
        }
    } else {
        $needReconfig = $true
    }
}

if ($target -ne "esp32p4") {
    Write-Host "[target] sdkconfig target='$target' -> switching to esp32p4 (regenerates sdkconfig + build)" -ForegroundColor Yellow
    $rc = Invoke-Idf @("-DCMAKE_MAKE_PROGRAM=$ninjaExe", "set-target", "esp32p4")
    if ($rc -ne 0) { throw "idf.py set-target esp32p4 failed (exit $rc)" }
} else {
    Write-Host "[target] esp32p4 already configured" -ForegroundColor Green
}

if (-not (Test-Path "build\build.ninja")) {
    Write-Host "[cmake] build.ninja 不存在，先 reconfigure" -ForegroundColor Yellow
    $rc = Invoke-Idf @("-DCMAKE_MAKE_PROGRAM=$ninjaExe", "reconfigure")
    if ($rc -ne 0) { throw "idf.py reconfigure failed (exit $rc)" }
} elseif ($needReconfig) {
    Write-Host "[cmake] 同步 CMAKE_MAKE_PROGRAM 到 CMakeCache（只重新配置，不清理目标文件）" -ForegroundColor Yellow
    $rc = Invoke-Idf @("-DCMAKE_MAKE_PROGRAM=$ninjaExe", "reconfigure")
    if ($rc -ne 0) { throw "idf.py reconfigure failed (exit $rc)" }
}

Write-Host "[build] ninja 增量编译（并行 $Jobs 个任务）" -ForegroundColor Cyan

# 编译前先看一眼提交内存余量：低于 1.5 GB 时 -j2 也可能失败，
# 与其等 20 分钟后在某个随机文件上 OOM，不如现在提示。
$os = Get-CimInstance Win32_OperatingSystem
$freeCommitMB = [math]::Round($os.FreeVirtualMemory / 1KB, 0)
if ($freeCommitMB -lt 1536) {
    Write-Host ("[warn] 提交内存只剩 $freeCommitMB MB（物理内存 7.7 GB 已用满，页面文件也接近上限）。") -ForegroundColor Yellow
    Write-Host "       建议先关掉几个大户再编译：多余的 VS Code 窗口、Edge 标签页、微信、Acrobat。" -ForegroundColor Yellow
    Write-Host "       若仍然 OOM，用 .\build.bat -Jobs 1 串行编译（慢，但一定过得去）。" -ForegroundColor Yellow
} else {
    Write-Host "[mem] 提交内存余量 $freeCommitMB MB" -ForegroundColor Green
}

# IDF 通过这个环境变量给 ninja 传 -j，不设就是 CPU 核心数（这里必然 OOM）
$env:IDF_PY_BUILD_JOBS = $Jobs

# 直接调用固定版本的 ninja：只编译发生变化的文件。
# 不经过 idf.py，避免每次多一次 CMake 检查/环境往返；build.ninja 过期时
# ninja 自己会按规则重新跑 cmake 配置。
& $ninjaExe -C build "-j$Jobs" 2>&1 | ForEach-Object { Write-Host $_ }
if ($LASTEXITCODE -ne 0) { throw "ninja build failed (exit $LASTEXITCODE)" }

if ($Flash) {
    Write-Host "[flash] idf.py -p $Port flash monitor" -ForegroundColor Cyan
    idf.py -p $Port flash monitor
} elseif ($Monitor) {
    Write-Host "[monitor] idf.py -p $Port monitor" -ForegroundColor Cyan
    idf.py -p $Port monitor
} else {
    Write-Host "[done] build ok. Use -Flash to burn, -Monitor to open serial." -ForegroundColor Green
}
