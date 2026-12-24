<#
.SYNOPSIS
  调试启动脚本：build → install → 从 install 目录启动 master

.DESCRIPTION
  为什么先 install 再启动（#168）：
    build/ 是中间产物目录，二进制在那里会被下次构建重链；Windows 上这会导致
    LNK1168（文件被运行中的进程占用）。install/ 是唯一产物源：运行、部署、
    打包同源。

  DZTRADER_HOME 默认 <repo>\.dztrader_dev；已设置则尊重调用方，但值必须是绝对路径
  （相对值在 dz* 进程启动时即失败，不按 cwd 归一化）。

  停栈作用域（#1152）：-Stop 默认只停 DZTRADER_HOME 等于目标 home 的 dztraderd master
  （目标 home = 已设置的 $env:DZTRADER_HOME，默认 <repo>\.dztrader_dev；比较前经
  [System.IO.Path]::GetFullPath 规范化）。Windows 上以 master 命令行里的显式配置路径
  （<home>\configs\dztraderd.json，启动时由本脚本作为 argv[1] 传入，等价于默认配置路径）
  作为可证归属：用 CIM Win32_Process.CommandLine 解析出 dztraderd.json 参数，GetFullPath
  后与目标配置路径 OrdinalIgnoreCase 精确比较，只有匹配才 Stop-Process -Force。
  属于其它 home/worktree（如 .cache\verify_run 隔离栈）、CommandLine 缺失或没有配置路径
  （无法证明归属）、或 CIM 不可用 → 一律不杀，仅打印提示（宁留提示）；随后仍以目标
  DZTRADER_HOME 运行 master --cleanup-orphans（只操作目标 home 的 children.db：读取并清空
  children 表，不碰其它 home）。
  若停栈后目标 home 仍有 master 未退出：打印 warning（含 remaining=N），-Stop 退出 1、
  构建预检中止 build/install（不继续），均不打印「已停止」；无残留才打印「已停止」并返回 0。
  -All 仅可与 -Stop 同用：保留旧按名全局强杀行为（不分 home/路径），并打印醒目警告。
  默认构建路径的停栈预检按同一 CIM 归类：只停目标 home 的 master；他栈/无法证明归属
  只提示、不停，继续构建；目标 home 的停栈返回失败则中止构建。
  停栈后复核口径：Get-Process -Name dztraderd / Get-Process -Name dzweb。
  DSH 每个 bash 调用是独立 PID namespace：跨调用看不到别的 namespace 的进程，
  -Stop 只能看到当前会话可见、可证明属于目标 home 的 master。

  启动前比对 install\<plat>\<arch>\<cfg>\BUILD_INFO 与当前 HEAD（#515）：不一致或缺失
  时打 warning（含两侧 commit 与 built_at）并提示重建，**不阻断启动**——旧产物仍可启动，
  但「跑的是哪一版」必须可见。校验逻辑在 scripts\check_build_info.py（与 run-dev.sh 共用）。

.PARAMETER Stop
  只停 DZTRADER_HOME 等于目标 home 的 dztraderd dev 栈（不 build 不启动）；
  其它 home / worktree 的栈与无法证明归属的进程不动，仅打印提示。
.PARAMETER All
  仅与 -Stop 同用：全局停栈逃生口，按名强杀所有 dztraderd（不分 DZTRADER_HOME / 项目路径）。
.PARAMETER NoBuild
  跳过 build/install，直接启动
.PARAMETER Config
  Release 或 Debug（默认 Release；Debug 仅本地）
.EXAMPLE
  .\scripts\run-dev.ps1                          # build + install + 启动 master
  .\scripts\run-dev.ps1 -NoBuild                 # 直接启动
  .\scripts\run-dev.ps1 -Config Debug            # Debug（仅本地）
  .\scripts\run-dev.ps1 -Stop                    # 只停目标 DZTRADER_HOME 的 dev 栈
  .\scripts\run-dev.ps1 -Stop -All               # 全局逃生口：按名强杀所有 dztraderd
#>
param(
    [switch]$Stop,

    [switch]$All,

    [switch]$NoBuild,

    [ValidateSet('Release','Debug')]
    [string]$Config = 'Release'
)

$ErrorActionPreference = 'Stop'

# -All 仅可与 -Stop 同用（#1152）：单独给出是参数错误，不能默默当成全局停栈。
if ($All -and -not $Stop) {
    Write-Host "error: -All 仅可与 -Stop 同用（全局停栈请显式: .\scripts\run-dev.ps1 -Stop -All）" -ForegroundColor Red
    exit 1
}

$project_root = (Resolve-Path "$PSScriptRoot/..").Path
$install_dir = Join-Path $project_root "install\windows\x86_64\$Config"
$master_exe = Join-Path $install_dir "dztraderd.exe"

# DZTRADER_HOME 必须在任何 dz* 可执行文件之前设置（含 --cleanup-orphans）：
# 漏设会让进程在真实 home 下建 shm/db/configs（AGENTS.md 硬门禁 2）。
# 优先尊重调用方已设置的值：并行跑多个栈时靠它隔离。
if (-not $env:DZTRADER_HOME) {
    $env:DZTRADER_HOME = Join-Path $project_root ".dztrader_dev"
}

# 目标配置路径 = master 的 argv[1] 接口（apps/master/main.cpp；缺省即 <home>\configs\dztraderd.json）。
# 启动时显式传它（& $master_exe $master_config），Windows 上才能从 Win32_Process.CommandLine
# 证明「这个 dztraderd 属于目标 home」（#1152）。
$master_config = [System.IO.Path]::GetFullPath((Join-Path $env:DZTRADER_HOME "configs\dztraderd.json"))

# 把 Windows 命令行解析成 token（支持带引号/不带引号的参数；路径里的反斜杠按字面保留）。
function ConvertFrom-DzCommandLine {
    param([string]$CommandLine)
    $tokens = New-Object System.Collections.ArrayList
    if (-not $CommandLine) {
        return $tokens.ToArray()
    }
    $pattern = '"([^"]*)"|(\S+)'
    foreach ($m in [regex]::Matches($CommandLine, $pattern)) {
        if ($m.Groups[1].Success) {
            [void]$tokens.Add($m.Groups[1].Value)
        } else {
            [void]$tokens.Add($m.Groups[2].Value)
        }
    }
    return $tokens.ToArray()
}

# 从 master 命令行里取配置路径参数（dztraderd.json；argv[1]，跳过 -- 开头的开关）。
function Get-DzMasterConfigPath {
    param([string]$CommandLine)
    $tokens = @(ConvertFrom-DzCommandLine -CommandLine $CommandLine)
    if ($tokens.Count -lt 2) {
        return $null
    }
    for ($i = 1; $i -lt $tokens.Count; $i++) {
        $token = [string]$tokens[$i]
        if (-not $token) { continue }
        if ($token.StartsWith('--')) { continue }
        if ($token -match '\.json$') {
            return $token
        }
    }
    return $null
}

# 通过 CIM Win32_Process 枚举 dztraderd.exe 并解析命令行配置路径。
# 返回 @{ Available = $true/$false; Error = ''; Items = @(...) }；
# Available=$false 表示 CIM 不可用（调用方保守处理：不杀任何进程）。
function Get-DzMasterProcesses {
    $result = @{ Available = $true; Error = ''; Items = @() }
    try {
        $cim = @(Get-CimInstance -ClassName Win32_Process -Filter "Name = 'dztraderd.exe'" -ErrorAction Stop)
    } catch {
        $result.Available = $false
        $result.Error = [string]$_.Exception.Message
        return $result
    }
    $items = New-Object System.Collections.ArrayList
    foreach ($proc in $cim) {
        $cmdLine = ''
        try { $cmdLine = [string]$proc.CommandLine } catch { $cmdLine = '' }
        $exePath = ''
        try { $exePath = [string]$proc.ExecutablePath } catch { $exePath = '' }
        $configPath = Get-DzMasterConfigPath -CommandLine $cmdLine
        [void]$items.Add([pscustomobject]@{
            ProcessId = [int]$proc.ProcessId
            CommandLine = $cmdLine
            ConfigPath = $configPath
            ExePath = $exePath
        })
    }
    $result.Items = @($items.ToArray())
    return $result
}

# 归类一个 dztraderd 候选：target（配置路径 == 目标）/ other（属于别的 home/worktree）/
# unknown（CommandLine 为空、没有 dztraderd.json 参数、相对路径或无法解析 → 无法证明归属）。
function Get-DzMasterOwnership {
    param(
        [object]$Master,
        [string]$TargetConfigPath
    )
    if (-not $Master.ConfigPath) {
        return @{ Kind = 'unknown'; Path = '' }
    }
    $raw = [string]$Master.ConfigPath
    if (-not [System.IO.Path]::IsPathRooted($raw)) {
        return @{ Kind = 'unknown'; Path = $raw }
    }
    try {
        $candidate = [System.IO.Path]::GetFullPath($raw)
        $target = [System.IO.Path]::GetFullPath($TargetConfigPath)
    } catch {
        return @{ Kind = 'unknown'; Path = $raw }
    }
    if ([string]::Equals($candidate, $target, [System.StringComparison]::OrdinalIgnoreCase)) {
        return @{ Kind = 'target'; Path = $candidate }
    }
    return @{ Kind = 'other'; Path = $candidate }
}

# 等待被停的 pid 退出（轮询；避免依赖不同版本行为差异的等待参数）。
function Wait-DzProcessesExit {
    param(
        [int[]]$ProcessIds,
        [int]$TimeoutSeconds = 5
    )
    if (-not $ProcessIds -or $ProcessIds.Count -eq 0) {
        return
    }
    $deadline = (Get-Date).AddSeconds($TimeoutSeconds)
    while ((Get-Date) -lt $deadline) {
        $alive = $false
        foreach ($procId in $ProcessIds) {
            if (Get-Process -Id $procId -ErrorAction SilentlyContinue) {
                $alive = $true
                break
            }
        }
        if (-not $alive) {
            return
        }
        Start-Sleep -Milliseconds 100
    }
}

# 只停配置路径等于目标 home 的 master（#1152）；他栈/无法证明归属/CIM 不可用不杀。
# 之后仍以目标 DZTRADER_HOME 运行 master --cleanup-orphans（只清理目标 home 的 children.db）。
function Stop-DzTargetStack {
    param([string]$TargetConfigPath)

    $listing = Get-DzMasterProcesses
    $stopped = New-Object System.Collections.ArrayList
    $otherIds = New-Object System.Collections.ArrayList
    $unknownIds = New-Object System.Collections.ArrayList

    if (-not $listing.Available) {
        Write-Host "warning: CIM Win32_Process 不可用，无法证明 dztraderd 归属；-Stop 不杀任何进程（可用 -Stop -All 全局逃生口）" -ForegroundColor Yellow
        Write-Host "  cim_error=$($listing.Error)" -ForegroundColor Yellow
    } else {
        foreach ($proc in $listing.Items) {
            $owner = Get-DzMasterOwnership -Master $proc -TargetConfigPath $TargetConfigPath
            if ($owner.Kind -eq 'target') {
                try {
                    Stop-Process -Id $proc.ProcessId -Force -ErrorAction Stop
                    [void]$stopped.Add([int]$proc.ProcessId)
                    Write-Host "停止目标 home master | pid=$($proc.ProcessId) config=$($owner.Path)" -ForegroundColor Green
                } catch {
                    Write-Host "warning: 停止目标 master 失败 | pid=$($proc.ProcessId) error=$($_.Exception.Message)" -ForegroundColor Yellow
                }
            } elseif ($owner.Kind -eq 'other') {
                [void]$otherIds.Add([int]$proc.ProcessId)
                Write-Host "跳过其它 home/worktree 的 master（不杀） | pid=$($proc.ProcessId) config=$($owner.Path)" -ForegroundColor Yellow
            } else {
                [void]$unknownIds.Add([int]$proc.ProcessId)
                Write-Host "跳过无法证明归属的 master（CommandLine 为空或没有 dztraderd.json 参数，不杀） | pid=$($proc.ProcessId)" -ForegroundColor Yellow
            }
        }
    }

    if ($stopped.Count -gt 0) {
        Wait-DzProcessesExit -ProcessIds @($stopped.ToArray()) -TimeoutSeconds 5
    }

    # cleanup-orphans 仍以目标 DZTRADER_HOME 运行：只操作目标 home 的 children.db
    # （读取并清空 children 表），不碰其它 home 的 children.db/子进程。
    if (Test-Path $master_exe) {
        Write-Host "清理目标 home 僵尸子进程 | home=$env:DZTRADER_HOME" -ForegroundColor Cyan
        & $master_exe --cleanup-orphans 2>&1 | Out-Host
    } else {
        Write-Host "dztraderd.exe 不存在，跳过僵尸清理 | path=$master_exe" -ForegroundColor Yellow
    }

    $stillAlive = @()
    if ($stopped.Count -gt 0) {
        $stillAlive = @($stopped.ToArray() | Where-Object { Get-Process -Id $_ -ErrorAction SilentlyContinue })
    }
    Write-Host "stop summary: home=$env:DZTRADER_HOME target=$($stopped.Count) skipped_other_home=$($otherIds.Count) skipped_unknown=$($unknownIds.Count) still_alive=$($stillAlive.Count)" -ForegroundColor Cyan
    Write-Host "复核口径: Get-Process -Name dztraderd / Get-Process -Name dzweb；-Stop 只看得到当前会话可见、且可证明属于目标 home 的 master" -ForegroundColor Cyan
    if ($stillAlive.Count -gt 0) {
        Write-Host "warning: 目标 home 的 dev 栈未停干净 | home=$env:DZTRADER_HOME remaining=$($stillAlive.Count)（已强制终止）" -ForegroundColor Red
        return $false
    }
    Write-Host "已停止 (scope=target-home)" -ForegroundColor Green
    return $true
}

# -Stop -All：显式的旧全局逃生口（按名强杀所有 dztraderd，不分 home/路径）。
if ($Stop -and $All) {
    Write-Host "警告: -Stop -All 是全局停栈逃生口：不分 DZTRADER_HOME / 项目路径，会强杀所有 dztraderd 进程（含隔离验证栈与其它 worktree）" -ForegroundColor Red
    Write-Host "警告: 只停目标 home 请用: .\scripts\run-dev.ps1 -Stop" -ForegroundColor Red
    # 1. 强杀主进程（Windows 下 SIGINT 无法可靠传递给 boost::asio::signal_set）
    $master_procs = Get-Process -Name "dztraderd" -ErrorAction SilentlyContinue
    if ($master_procs) {
        $master_procs | Stop-Process -Force -ErrorAction SilentlyContinue
        Write-Host "已强制终止 master (dztraderd, -All)" -ForegroundColor Green
    } else {
        Write-Host "未发现运行中的 dztraderd" -ForegroundColor Yellow
    }

    # 2. 用 dztraderd --cleanup-orphans 清理僵尸子进程
    #    该 CLI 会读 children.db，比对 pid+exe_path，精确清理残留子进程。
    #    路径跟随 $Config，不再硬编码 Release（此前粘性 Debug 时停不掉）。
    if (Test-Path $master_exe) {
        Write-Host "清理僵尸子进程..." -ForegroundColor Cyan
        & $master_exe --cleanup-orphans 2>&1 | Out-Host
    } else {
        Write-Host "dztraderd.exe 不存在，跳过僵尸清理 | path=$master_exe" -ForegroundColor Yellow
    }
    exit 0
}

# -Stop：只停 DZTRADER_HOME 等于目标 home 的 master（#1152）。
if ($Stop) {
    if (-not (Stop-DzTargetStack -TargetConfigPath $master_config)) {
        exit 1
    }
    exit 0
}

# 默认: build → install → 启动
if (-not $NoBuild) {
    # install 会替换 install/ 下文件（web/ 是逐文件写入），运行中替换会让 dzweb
    # 读到半更新状态。先停栈 → 再 install → 再启动。
    # 预检按同一 CIM 归属归类（#1152）：只停目标 home 的 master；他栈 / 无法证明归属
    # 的 master 只提示、不停，继续构建。
    $precheck = Get-DzMasterProcesses
    $targetMasterCount = 0
    if (-not $precheck.Available) {
        Write-Host "warning: CIM Win32_Process 不可用，无法判断运行中的 dztraderd 是否属于目标 home；不停任何进程，继续构建" -ForegroundColor Yellow
    } else {
        foreach ($proc in $precheck.Items) {
            $owner = Get-DzMasterOwnership -Master $proc -TargetConfigPath $master_config
            if ($owner.Kind -eq 'target') {
                $targetMasterCount = $targetMasterCount + 1
                Write-Host "检测到目标 home 的 master 正在运行 | pid=$($proc.ProcessId) config=$($owner.Path)" -ForegroundColor Yellow
            } elseif ($owner.Kind -eq 'other') {
                Write-Host "提示: 检测到其它 home/worktree 的 master（不停他栈，继续构建） | pid=$($proc.ProcessId) config=$($owner.Path)" -ForegroundColor Yellow
            } else {
                Write-Host "提示: 检测到无法证明归属的 master（不停，继续构建） | pid=$($proc.ProcessId)" -ForegroundColor Yellow
            }
        }
    }
    if ($targetMasterCount -gt 0) {
        Write-Host "检测到目标 home 的 master 正在运行，只停目标栈再重建（避免 install 覆盖运行中的文件）" -ForegroundColor Yellow
        if (-not (Stop-DzTargetStack -TargetConfigPath $master_config)) {
            Write-Host "error: 目标 home 的 dev 栈未停干净，中止构建（避免 install 覆盖运行中文件）；请复核后重试: .\scripts\run-dev.ps1 -Stop" -ForegroundColor Red
            exit 1
        }
    }

    & "$PSScriptRoot\build.ps1" -Config $Config
    if ($LASTEXITCODE -ne 0) {
        Write-Error "build failed (config=$Config)"
        exit 1
    }

    Write-Host "install → $install_dir" -ForegroundColor Cyan
    $build_dir = Join-Path $project_root "build\windows\x86_64\$Config"
    & cmake --install $build_dir
    if ($LASTEXITCODE -ne 0) {
        Write-Error "install failed (build-dir=$build_dir)"
        exit 1
    }
}

if (-not (Test-Path $master_exe)) {
    Write-Error "可执行文件不存在: $master_exe`n请先运行: .\scripts\setup.ps1 -Config $Config"
    exit 1
}

# 构建身份校验（#515）：install 树里的二进制/前端是否对应当前 HEAD。
# 背景（#508 关单时实测）：产物原先没有任何 commit 标识，只能靠 mtime/hash 手工推断，
# 结论是宿主栈跑着旧二进制、前端静态文件却已被刷新——新旧混用难以解释。
# 只 warning 不阻断（#515 AC2）：旧产物仍可启动，但「跑的是哪一版」必须可见。
# 与 run-dev.sh 同一份判定实现（scripts/check_build_info.py），行为跨平台一致。
function Test-DzBuildIdentity {
    # 探测顺序与 sh 侧相反（那里 python3 优先）：Windows 上 `python3` 常常命中的是
    # Microsoft Store 的占位 stub（存在但一执行就报「未安装」），所以 py launcher /
    # python 先试，python3 兜底。
    $py = $null
    foreach ($candidate in @('py', 'python', 'python3')) {
        $cmd = Get-Command $candidate -ErrorAction SilentlyContinue
        if ($cmd) { $py = $cmd.Source; break }
    }
    if (-not $py) {
        Write-Host "warning: no python interpreter; build identity check skipped" -ForegroundColor Yellow
        # 早退也必须复位退出码：函数体里任何一条 return 都不能把「跳过校验」变成
        # 「上一条命令的失败码泄漏到后面」。
        $global:LASTEXITCODE = 0
        return
    }
    $infoPath = Join-Path $install_dir "BUILD_INFO"
    & $py (Join-Path $project_root "scripts\check_build_info.py") check `
        --info $infoPath --repo $project_root
    # 结论行（status=ok/stale/missing/...）与 warning 均直接落到控制台：
    # 这份输出就是「启动栈含新二进制」的取证。
    if ($LASTEXITCODE -ne 0) {
        Write-Host "warning: install tree does not match HEAD; the running stack may be stale" -ForegroundColor Yellow
    }
    # 校验永不阻断启动（#515 AC2）：check_build_info 的退出码只用于日志分类。
    # 复位是必须的——否则 `$LASTEXITCODE` 会一直停在非 0，污染调用方/CI 的观感。
    # 注意它不影响 `& $master_exe`：那条命令会自己写新的 $LASTEXITCODE。
    $global:LASTEXITCODE = 0
}

Test-DzBuildIdentity

if ($Config -eq 'Debug') {
    Write-Host ""
    Write-Host "=== DEBUG BUILD - 仅本地调试，禁止部署生产 ===" -ForegroundColor Yellow
    Write-Host ""
}

Write-Host "启动 master | config=$Config home=$env:DZTRADER_HOME exe=$master_exe master_config=$master_config" -ForegroundColor Cyan
& $master_exe $master_config
