<#
.SYNOPSIS
Builds AppSandbox and updates this machine's AppSandbox installation.

.DESCRIPTION
Reads LOCAL_INSTALL from the .env file in the repository root. LOCAL_INSTALL is the
folder that holds this machine's AppSandbox installation, or an empty folder for a
new one. For example:

    LOCAL_INSTALL=C:\Program Files\AppSandbox

The script asks for administrator rights (UAC) as soon as it starts. It then:

  1. Checks .env and LOCAL_INSTALL.
  2. Builds the solution (Release, for this machine's architecture).
  3. If AppSandbox is running, shuts down every running VM through AppSandbox's local
     API, waits for the VMs to power off, then shuts AppSandbox down.
  4. Copies the new build into LOCAL_INSTALL, backing up each file it replaces.
  5. Starts AppSandbox again, with the arguments it was running with.
  6. For each Windows VM in turn: starts it without a viewer, updates its Guest
     Add-on (the vm_guest_update API operation), then shuts it down gracefully.

Nothing is shut down or changed if the checks or the build fail. The script also
stops without shutting anything down if a VM is still being built or installed. If
a VM doesn't power off within -GuestShutdownTimeoutSeconds, the script stops and
leaves AppSandbox running.

A guest whose Guest Add-on predates self-updating is reported as needing a one-time
update by hand (see VM-UPGRADE.md). A failed guest doesn't stop the others; the
script exits with code 1 after trying them all.

Each run keeps its log and backups in bin\LocalInstall\<timestamp>\. To roll back,
copy that run's backup\ folder over LOCAL_INSTALL and delete the files listed in
added-files.txt.

If the installation has Microsoft-signed guest drivers and the build's drivers are
only test-signed, the installed drivers are kept, so new VMs work without Test Mode.

.PARAMETER InstallDirectory
The installation folder to update. When given, it is used instead of LOCAL_INSTALL,
and .env isn't read.

.PARAMETER SkipBuild
Install the existing build in bin\ instead of building first.

.PARAMETER SkipGuests
Update only the host installation, not the VMs' Guest Add-on.

.PARAMETER GuestShutdownTimeoutSeconds
How long to wait for a VM to power off. The default is 300 seconds.

.PARAMETER GuestBootTimeoutSeconds
How long to wait for a VM's guest agent to come online. The default is 600 seconds.

.PARAMETER GuestUpdateTimeoutSeconds
How long to wait for a VM's Guest Add-on update to finish. The default is 900 seconds.

.EXAMPLE
.\tools\UpdateLocalInstall.ps1
#>
[CmdletBinding()]
param(
    [string]$InstallDirectory,
    [switch]$SkipBuild,
    [switch]$SkipGuests,

    [ValidateRange(30, 3600)]
    [int]$GuestShutdownTimeoutSeconds = 300,
    [ValidateRange(60, 7200)]
    [int]$GuestBootTimeoutSeconds = 600,
    [ValidateRange(60, 7200)]
    [int]$GuestUpdateTimeoutSeconds = 900,

    # Set by the script when it relaunches itself with administrator rights.
    [Parameter(DontShow)][string]$RunDirectory,
    [Parameter(DontShow)][int]$ParentProcessId = 0
)

$ErrorActionPreference = 'Stop'
$script:Repo = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '..')).Path
$script:LogWriter = $null
$script:EchoToHost = $true
$script:Stage = 'setup'
# Build byproducts that never go into an installation.
$script:SkipPatterns = @('*.pdb', '*.ilk', '*.lib', '*.exp', '*.iobj', '*.ipdb', '*.log', '*.pyc')

# ---------------------------------------------------------------------- logging

function Write-LogLine([string]$Line) {
    $color = if ($Line.StartsWith('ERROR: ')) { 'Red' }
             elseif ($Line.StartsWith('WARNING: ')) { 'Yellow' }
             elseif ($Line.StartsWith('==> ')) { 'Cyan' }
             else { $null }
    if ($color) { Write-Host $Line -ForegroundColor $color } else { Write-Host $Line }
}

function Write-Log {
    param([string]$Message = '', [ValidateSet('Info', 'Step', 'Warn', 'Error')][string]$Level = 'Info')
    $line = switch ($Level) {
        'Step'  { '==> [{0}] {1}' -f (Get-Date -Format 'HH:mm:ss'), $Message }
        'Warn'  { 'WARNING: ' + $Message }
        'Error' { 'ERROR: ' + $Message }
        default { $Message }
    }
    if ($script:LogWriter) { $script:LogWriter.WriteLine($line) }
    if ($script:EchoToHost) { Write-LogLine $line }
}

# -------------------------------------------------------------------- elevation

function Test-Administrator {
    $principal = New-Object Security.Principal.WindowsPrincipal([Security.Principal.WindowsIdentity]::GetCurrent())
    $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

function New-RunDirectory {
    $dir = Join-Path $script:Repo ('bin\LocalInstall\' + (Get-Date -Format 'yyyyMMdd-HHmmss'))
    New-Item -ItemType Directory -Force -Path $dir | Out-Null
    $dir
}

# Relaunches this script with administrator rights in a hidden window, shows its log
# here as it is written, and returns its exit code.
function Invoke-Elevated {
    $runDir = New-RunDirectory
    $log = Join-Path $runDir 'update.log'
    [IO.File]::WriteAllText($log, '')
    $hostExe = (Get-Process -Id $PID).Path
    $argList = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', "`"$PSCommandPath`"",
                 '-GuestShutdownTimeoutSeconds', $GuestShutdownTimeoutSeconds,
                 '-GuestBootTimeoutSeconds', $GuestBootTimeoutSeconds,
                 '-GuestUpdateTimeoutSeconds', $GuestUpdateTimeoutSeconds,
                 '-RunDirectory', "`"$runDir`"", '-ParentProcessId', $PID)
    # A trailing backslash would escape the closing quote.
    if ($InstallDirectory) { $argList += @('-InstallDirectory', "`"$($InstallDirectory.TrimEnd('\'))`"") }
    if ($SkipBuild) { $argList += '-SkipBuild' }
    if ($SkipGuests) { $argList += '-SkipGuests' }
    $argList = $argList -join ' '
    Write-Host 'Requesting administrator rights...'
    try {
        $child = Start-Process -FilePath $hostExe -ArgumentList $argList -Verb RunAs -WindowStyle Hidden -PassThru
    } catch {
        Write-LogLine "ERROR: The update needs administrator rights. ($($_.Exception.Message))"
        return 1
    }
    $null = $child.Handle   # keeps the handle so ExitCode is available later

    $stream = [IO.File]::Open($log, 'Open', 'Read', 'ReadWrite, Delete')
    $reader = New-Object IO.StreamReader($stream, (New-Object Text.UTF8Encoding($false)))
    $wroteLog = $false
    try {
        while ($true) {
            $line = $reader.ReadLine()
            if ($null -ne $line) { $wroteLog = $true; Write-LogLine $line; continue }
            if ($child.HasExited) {
                while ($null -ne ($line = $reader.ReadLine())) { $wroteLog = $true; Write-LogLine $line }
                break
            }
            Start-Sleep -Milliseconds 250
        }
    } finally {
        $reader.Dispose()
        if (-not $child.HasExited) {
            # Interrupted (Ctrl+C). The elevated copy checks for this file before it
            # shuts anything down.
            [IO.File]::WriteAllText((Join-Path $runDir 'cancel'), '')
            Write-LogLine "WARNING: Cancelling. If the update had already started shutting down AppSandbox, it finishes. Log: $log"
        }
    }
    $child.WaitForExit()
    $code = $child.ExitCode
    if ($code -ne 0 -and -not $wroteLog) {
        Write-LogLine "ERROR: The elevated update exited with code $code before writing its log."
    }
    if ($code -ne 0) { Write-LogLine "Log: $log" }
    $code
}

function Assert-NotCancelled {
    if (-not $ParentProcessId) { return }
    $cancelled = (Test-Path -LiteralPath (Join-Path $RunDirectory 'cancel')) -or
                 -not (Get-Process -Id $ParentProcessId -ErrorAction SilentlyContinue)
    if ($cancelled) { throw 'Cancelled before AppSandbox was shut down. Nothing was changed.' }
}

# ------------------------------------------------------------------ .env checks

function Read-DotEnv([string]$Path) {
    $vars = @{}
    $number = 0
    foreach ($raw in [IO.File]::ReadAllLines($Path)) {
        $number++
        $line = $raw.Trim()
        if (-not $line -or $line.StartsWith('#')) { continue }
        if ($line -notmatch '^(?:export\s+)?([A-Za-z_][A-Za-z0-9_]*)\s*=\s*(.*)$') {
            Write-Log ".env line $number isn't NAME=value, so it was ignored: $raw" 'Warn'
            continue
        }
        $name = $Matches[1]
        $value = $Matches[2].Trim()
        if ($value -match '^"(.*)"$' -or $value -match "^'(.*)'$") { $value = $Matches[1] }
        else { $value = ($value -replace '\s+#.*$', '').Trim() }
        $vars[$name] = $value
    }
    $vars
}

function Test-PathWithin([string]$Path, [string]$Parent) {
    if (-not $Path -or -not $Parent) { return $false }
    $p = [IO.Path]::GetFullPath($Path).TrimEnd('\')
    $q = [IO.Path]::GetFullPath($Parent).TrimEnd('\')
    $p.Equals($q, [StringComparison]::OrdinalIgnoreCase) -or
        $p.StartsWith($q + '\', [StringComparison]::OrdinalIgnoreCase)
}

# Returns the installation folder from -InstallDirectory or LOCAL_INSTALL, or throws if
# it can't be used.
function Resolve-InstallDirectory {
    if ($InstallDirectory) {
        $raw = $InstallDirectory
        $what = "-InstallDirectory ($raw)"
    } else {
        $envFile = Join-Path $script:Repo '.env'
        if (-not (Test-Path -LiteralPath $envFile -PathType Leaf)) {
            throw "There is no .env file at $envFile. Create one with a line such as: LOCAL_INSTALL=C:\Program Files\AppSandbox"
        }
        $vars = Read-DotEnv $envFile
        if (-not $vars.ContainsKey('LOCAL_INSTALL') -or [string]::IsNullOrWhiteSpace($vars['LOCAL_INSTALL'])) {
            throw "LOCAL_INSTALL is not set in $envFile."
        }
        $raw = $vars['LOCAL_INSTALL']
        $what = "LOCAL_INSTALL ($raw)"
    }
    $value = [Environment]::ExpandEnvironmentVariables($raw).Trim()

    if ($value -match '^(\\\\|//)') {
        throw "$what is a network path. AppSandbox must be installed on a local drive."
    }
    if ($value -notmatch '^[A-Za-z]:[\\/]') {
        throw "$what must be a full path that starts with a drive letter, such as C:\Program Files\AppSandbox."
    }
    if ($value.IndexOfAny([IO.Path]::GetInvalidPathChars()) -ge 0 -or
        $value.Substring(2).IndexOfAny([char[]]'*?<>|":') -ge 0) {
        throw "$what is not a valid directory path."
    }
    try { $full = [IO.Path]::GetFullPath($value).TrimEnd('\') }
    catch { throw "$what is not a valid directory path. $($_.Exception.Message)" }

    if ($full.Length -le 2) { throw "$what is a drive root. Use a folder, such as $full\AppSandbox." }
    if (Test-Path -LiteralPath $full -PathType Leaf) { throw "$what is a file, not a directory." }
    if (-not (Test-Path -LiteralPath $full -PathType Container)) {
        throw "$what does not exist. Create the folder for a new installation, or set LOCAL_INSTALL to the existing one."
    }

    $drive = New-Object IO.DriveInfo($full.Substring(0, 1))
    if (-not $drive.IsReady) { throw "$what is on drive $($drive.Name), which isn't ready." }
    if ($drive.DriveType -ne [IO.DriveType]::Fixed) {
        throw "$what is on a $($drive.DriveType.ToString().ToLower()) drive. AppSandbox must be installed on a local fixed drive."
    }
    if ($drive.DriveFormat -notin @('NTFS', 'ReFS')) {
        throw "$what is on a $($drive.DriveFormat) volume. AppSandbox must be installed on an NTFS or ReFS volume."
    }

    $forbidden = @(
        @{ Path = $env:windir; Why = 'the Windows folder' },
        @{ Path = $script:Repo; Why = 'this repository, where the build output lives' },
        @{ Path = (Join-Path $env:ProgramData 'AppSandbox'); Why = "AppSandbox's data folder" }
    )
    foreach ($f in $forbidden) {
        if (Test-PathWithin $full $f.Path) { throw "$what is inside $($f.Why) ($($f.Path)). Install AppSandbox somewhere else." }
    }

    $exe = Join-Path $full 'AppSandbox.exe'
    if (Test-Path -LiteralPath $exe -PathType Leaf) {
        $product = (Get-Item -LiteralPath $exe).VersionInfo.ProductName
        $looksRight = ($product -match '^App ?Sandbox$') -or
                      (-not $product -and (Test-Path -LiteralPath (Join-Path $full 'appsandbox_core.dll')))
        if (-not $looksRight) {
            throw "$what contains an AppSandbox.exe whose product name is '$product', so it isn't an App Sandbox installation."
        }
        $isNew = $false
    } elseif (@(Get-ChildItem -LiteralPath $full -Force | Select-Object -First 1).Count -eq 0) {
        $isNew = $true
    } else {
        throw "$what is not empty and doesn't contain an AppSandbox installation. Use the existing installation's folder or an empty folder."
    }

    $probe = Join-Path $full ('.asb-write-test-' + [guid]::NewGuid().ToString('N'))
    try { [IO.File]::WriteAllText($probe, ''); Remove-Item -LiteralPath $probe -Force }
    catch { throw "$what can't be written to, even with administrator rights. $($_.Exception.Message)" }

    [pscustomobject]@{ Path = $full; IsNew = $isNew }
}

# ------------------------------------------------------------------------ build

function Get-HostPlatform {
    $arch = if ($env:PROCESSOR_ARCHITEW6432) { $env:PROCESSOR_ARCHITEW6432 } else { $env:PROCESSOR_ARCHITECTURE }
    switch ($arch) {
        'AMD64' { 'x64' }
        'ARM64' { 'ARM64' }
        default { throw "AppSandbox doesn't support this machine's architecture ($arch)." }
    }
}

function Find-MSBuild([string]$Platform) {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    if (-not (Test-Path -LiteralPath $vswhere)) { throw 'Visual Studio was not found (vswhere.exe is missing).' }
    # The projects use the Visual Studio 2022 (v143) toolset, so prefer a VS 2022 install.
    $roots = @(& $vswhere -products * -requires Microsoft.Component.MSBuild -version '[17.0,18.0)' -latest -property installationPath) +
             @(& $vswhere -products * -requires Microsoft.Component.MSBuild -latest -property installationPath)
    $native = if ($Platform -eq 'ARM64') { 'arm64' } else { 'amd64' }
    foreach ($root in ($roots | Where-Object { $_ })) {
        foreach ($rel in @("MSBuild\Current\Bin\$native\MSBuild.exe", 'MSBuild\Current\Bin\MSBuild.exe')) {
            $candidate = Join-Path $root $rel
            if (Test-Path -LiteralPath $candidate) { return $candidate }
        }
    }
    throw 'MSBuild was not found. Install Visual Studio 2022 with the C++ desktop workload and the WDK.'
}

. (Join-Path $PSScriptRoot 'WinUIRuntimeFiles.ps1')

function Invoke-Build([string]$Platform, [string]$BinDir) {
    $msbuild = Find-MSBuild $Platform
    Write-Log "MSBuild: $msbuild"
    # Stop the packaging project from signing and zipping a release during this build.
    $env:ASB_SKIP_PACKAGE_PROJECT = '1'
    # A local build doesn't need the WDK's Spectre-mitigated libraries, which are often
    # not installed.
    $msbuildArgs = @((Join-Path $script:Repo 'AppSandbox.sln'), '/restore', '/t:Build', '/p:Configuration=Release',
                     "/p:Platform=$Platform", '/p:Driver_SpectreMitigation=false', '/m', '/v:minimal', '/nologo')
    # The driver packages' post-build steps run Windows PowerShell. Under PowerShell 7,
    # PSModulePath lists PowerShell 7's modules first, and Windows PowerShell then fails
    # to load Get-AuthenticodeSignature. Give MSBuild the Windows PowerShell default.
    $savedModulePath = $env:PSModulePath
    $env:PSModulePath = (@(
        (Join-Path ([Environment]::GetFolderPath('MyDocuments')) 'WindowsPowerShell\Modules'),
        [Environment]::GetEnvironmentVariable('PSModulePath', 'Machine')
    ) | Where-Object { $_ }) -join ';'
    $ErrorActionPreference = 'Continue'   # MSBuild output on stderr is not a script error
    try {
        & $msbuild @msbuildArgs 2>&1 | ForEach-Object { Write-Log "  $_" }
        $code = $LASTEXITCODE
    } finally {
        $ErrorActionPreference = 'Stop'
        $env:PSModulePath = $savedModulePath
    }
    if ($code -ne 0) { throw "The build failed (MSBuild exit code $code)." }
    Write-Log "Build succeeded: $BinDir"
}

# --------------------------------------------------------------- install layout

function Get-TreeFiles([string]$SourceDir, [string]$DestPrefix) {
    $base = $SourceDir.TrimEnd('\')
    Get-ChildItem -LiteralPath $base -Recurse -File -Force | Where-Object {
        $file = $_
        $file.FullName -notmatch '\\__pycache__\\' -and -not ($script:SkipPatterns | Where-Object { $file.Name -like $_ })
    } | ForEach-Object {
        [pscustomobject]@{ Source = $_.FullName; Relative = Join-Path $DestPrefix $_.FullName.Substring($base.Length + 1) }
    }
}

function Test-MicrosoftSignedCatalog([string]$Path) {
    if (-not (Test-Path -LiteralPath $Path)) { return $false }
    $sig = Get-AuthenticodeSignature -LiteralPath $Path
    $sig.Status -eq 'Valid' -and $sig.SignerCertificate -and $sig.SignerCertificate.Subject -match 'Microsoft'
}

function Get-DriverFiles([string]$BinDir, [string]$InstallDir) {
    $built = Join-Path $BinDir 'drivers'
    $installed = Join-Path $InstallDir 'drivers'
    if (-not (Test-Path -LiteralPath $built -PathType Container)) {
        if (Test-Path -LiteralPath $installed -PathType Container) {
            Write-Log "The build has no drivers folder ($built), so the installed guest drivers are kept." 'Warn'
            return @()
        }
        throw "The build has no drivers folder ($built), and the installation has none either."
    }
    # Decide per driver (VDD, VAD, SHM): each one has its own catalog and signature.
    $keep = @()
    $testSigned = @()
    foreach ($cat in @(Get-ChildItem -LiteralPath $built -Filter '*.cat' -File)) {
        $builtSigned = Test-MicrosoftSignedCatalog $cat.FullName
        if (-not $builtSigned -and (Test-MicrosoftSignedCatalog (Join-Path $installed $cat.Name))) { $keep += $cat.BaseName }
        elseif (-not $builtSigned) { $testSigned += $cat.BaseName }
    }
    if ($keep.Count) {
        Write-Log "Keeping the installed Microsoft-signed $($keep -join ', ') driver(s), because the built ones are only test-signed."
    }
    if ($testSigned.Count) {
        Write-Log "Installing test-signed $($testSigned -join ', ') driver(s). New Windows VMs need Test Mode to use them." 'Warn'
    }
    @(Get-TreeFiles $built 'drivers') | Where-Object {
        [IO.Path]::GetFileNameWithoutExtension($_.Source) -notin $keep
    }
}

# Lists every file to copy into the installation, as { Source, Relative }.
function Get-InstallPlan([string]$BinDir, [string]$InstallDir) {
    $plan = New-Object System.Collections.Generic.List[object]
    foreach ($name in @('AppSandbox.exe', 'appsandbox_core.dll', 'WebView2Loader.dll')) {
        $src = Join-Path $BinDir $name
        if (-not (Test-Path -LiteralPath $src -PathType Leaf)) { throw "The build output is missing $name ($src)." }
        $plan.Add([pscustomobject]@{ Source = $src; Relative = $name })
    }
    foreach ($name in @('AppSandboxDrag.exe', 'iso-patch.exe', 'appsandbox-cuda-updater.exe')) {
        $src = Join-Path $BinDir $name
        if (Test-Path -LiteralPath $src -PathType Leaf) { $plan.Add([pscustomobject]@{ Source = $src; Relative = $name }) }
    }
    foreach ($f in (Get-AppSandboxWinUIRuntimeFiles $BinDir)) { $plan.Add($f) }
    foreach ($sub in @('resources', 'web')) {
        $src = Join-Path $BinDir $sub
        if (-not (Test-Path -LiteralPath $src -PathType Container)) { throw "The build output is missing its $sub folder ($src)." }
        foreach ($f in @(Get-TreeFiles $src $sub)) { $plan.Add($f) }
    }
    foreach ($f in @(Get-DriverFiles $BinDir $InstallDir)) { $plan.Add($f) }

    $sdk = Join-Path $script:Repo 'tools\headless-api'
    foreach ($name in @('asb.py', 'README.md')) {
        $plan.Add([pscustomobject]@{ Source = (Join-Path $sdk $name); Relative = (Join-Path 'headless-api' $name) })
    }
    foreach ($sub in @('examples', 'tests')) {
        foreach ($f in @(Get-TreeFiles (Join-Path $sdk $sub) (Join-Path 'headless-api' $sub))) { $plan.Add($f) }
    }
    $plan
}

function Test-SameFile([string]$A, [string]$B) {
    (Get-Item -LiteralPath $A).Length -eq (Get-Item -LiteralPath $B).Length -and
        (Get-FileHash -LiteralPath $A -Algorithm SHA256).Hash -eq (Get-FileHash -LiteralPath $B -Algorithm SHA256).Hash
}

function Copy-FileWithRetry([string]$Source, [string]$Destination) {
    for ($attempt = 1; ; $attempt++) {
        try { Copy-Item -LiteralPath $Source -Destination $Destination -Force; return }
        catch {
            if ($attempt -ge 5) { throw "Couldn't copy $Source to $Destination. $($_.Exception.Message)" }
            Start-Sleep -Seconds 1
        }
    }
}

function Update-Install($Plan, [string]$InstallDir, [string]$RunDir) {
    $backupRoot = Join-Path $RunDir 'backup'
    $added = New-Object System.Collections.Generic.List[string]
    $replaced = 0
    $unchanged = 0
    foreach ($item in $Plan) {
        $dest = Join-Path $InstallDir $item.Relative
        if (Test-Path -LiteralPath $dest -PathType Leaf) {
            if (Test-SameFile $item.Source $dest) { $unchanged++; continue }
            $backup = Join-Path $backupRoot $item.Relative
            New-Item -ItemType Directory -Force -Path (Split-Path $backup) | Out-Null
            Copy-Item -LiteralPath $dest -Destination $backup -Force
            $replaced++
            Write-Log "  updated  $($item.Relative)"
        } else {
            $added.Add($item.Relative)
            Write-Log "  added    $($item.Relative)"
        }
        New-Item -ItemType Directory -Force -Path (Split-Path $dest) | Out-Null
        Copy-FileWithRetry $item.Source $dest
    }
    if ($added.Count) { [IO.File]::WriteAllLines((Join-Path $RunDir 'added-files.txt'), $added) }
    Write-Log "$replaced updated, $($added.Count) added, $unchanged unchanged."
    if ($replaced) { Write-Log "The replaced files are backed up in $backupRoot." }
}

# ------------------------------------------------------------------ local API

function Get-ApiEndpoint {
    $path = Join-Path $env:ProgramData 'AppSandbox\host.json'
    if (-not (Test-Path -LiteralPath $path -PathType Leaf)) { return $null }
    try { $info = Get-Content -LiteralPath $path -Raw | ConvertFrom-Json } catch { return $null }
    if (-not $info.endpoint -or -not $info.token) { return $null }
    $info
}

function Invoke-AsbApi($Api, [string]$Method, [string]$Path, $Body = $null) {
    $request = [Net.WebRequest]::Create($Api.endpoint.TrimEnd('/') + '/v1' + $Path)
    $request.Method = $Method
    $request.Proxy = $null
    $request.Timeout = 30000
    $request.Headers['Authorization'] = 'Bearer ' + $Api.token
    if ($null -ne $Body) {
        $bytes = [Text.Encoding]::UTF8.GetBytes((ConvertTo-Json $Body -Compress -Depth 5))
        $request.ContentType = 'application/json'
        $request.ContentLength = $bytes.Length
        $stream = $request.GetRequestStream()
        try { $stream.Write($bytes, 0, $bytes.Length) } finally { $stream.Dispose() }
    }
    try {
        $response = $request.GetResponse()
    } catch {
        $e = $_.Exception
        while ($e -and -not ($e -is [Net.WebException])) { $e = $e.InnerException }
        if (-not $e -or -not $e.Response) { throw }
        $response = $e.Response
    }
    try {
        $reader = New-Object IO.StreamReader($response.GetResponseStream())
        $text = $reader.ReadToEnd()
        $reader.Dispose()
        $status = [int]$response.StatusCode
    } finally { $response.Dispose() }
    $json = $null
    if ($text) { try { $json = $text | ConvertFrom-Json } catch { } }
    [pscustomobject]@{ Status = $status; Body = $json; Text = $text }
}

function Get-ApiError($Response) {
    if ($Response.Body -and $Response.Body.error -and $Response.Body.error.message) {
        return "$($Response.Body.error.message) (HTTP $($Response.Status))"
    }
    "HTTP $($Response.Status) $($Response.Text)"
}

function Test-Api($Api) {
    try { (Invoke-AsbApi $Api 'GET' '/version').Status -eq 200 } catch { $false }
}

function Get-Vms($Api) {
    $r = Invoke-AsbApi $Api 'GET' '/vms'
    if ($r.Status -ne 200) { throw "Couldn't list VMs. $(Get-ApiError $r)" }
    @($r.Body.vms)
}

# ------------------------------------------------------------ stop and start

function Get-AppSandboxProcess { @(Get-CimInstance Win32_Process -Filter "Name = 'AppSandbox.exe'") }

function Get-CommandLineArguments([string]$CommandLine) {
    if ($CommandLine -match '^\s*("[^"]*"|\S+)\s*(.*)$') { return $Matches[2].Trim() }
    ''
}

function Wait-ProcessExit([int]$ProcessId, [int]$Seconds) {
    $deadline = (Get-Date).AddSeconds($Seconds)
    while (Get-Process -Id $ProcessId -ErrorAction SilentlyContinue) {
        if ((Get-Date) -ge $deadline) { return $false }
        Start-Sleep -Milliseconds 500
    }
    $true
}

function Stop-Guests($Api) {
    $vms = Get-Vms $Api
    $busy = @($vms | Where-Object { $_.building -or $_.state -in @('building', 'installing') })
    if ($busy.Count) {
        $names = ($busy | ForEach-Object { "$($_.name) ($($_.state))" }) -join ', '
        throw "These VMs are still being built or installed: $names. Wait for them to finish, then run the script again. Nothing was shut down."
    }
    $running = @($vms | Where-Object { $_.running })
    if (-not $running.Count) { Write-Log 'No VMs are running.'; return }
    foreach ($vm in $running) {
        if ($vm.state -eq 'stopping') { Write-Log "VM '$($vm.name)' is already shutting down."; continue }
        Write-Log "Shutting down VM '$($vm.name)'."
        $r = Invoke-AsbApi $Api 'POST' "/vm-ids/$($vm.id)/shutdown" @{}
        if ($r.Status -ge 300) { throw "Couldn't shut down VM '$($vm.name)'. $(Get-ApiError $r)" }
    }
    $deadline = (Get-Date).AddSeconds($GuestShutdownTimeoutSeconds)
    $nextReport = (Get-Date).AddSeconds(15)
    while ($true) {
        $still = @(Get-Vms $Api | Where-Object { $_.running })
        if (-not $still.Count) { Write-Log 'All VMs are powered off.'; return }
        $names = ($still | ForEach-Object { "$($_.name) ($($_.state))" }) -join ', '
        if ((Get-Date) -ge $deadline) {
            throw "These VMs didn't power off within $GuestShutdownTimeoutSeconds seconds: $names. AppSandbox was left running, and the installation wasn't changed."
        }
        if ((Get-Date) -ge $nextReport) { Write-Log "Waiting for: $names"; $nextReport = (Get-Date).AddSeconds(15) }
        Start-Sleep -Seconds 2
    }
}

# Stops helpers that still run from the installation after AppSandbox exits
# (for example the drag broker), so their files can be replaced.
function Stop-InstallProcesses([string]$InstallDir) {
    $deadline = (Get-Date).AddSeconds(10)
    while ($true) {
        $left = @(Get-CimInstance Win32_Process | Where-Object { $_.ExecutablePath -and (Test-PathWithin $_.ExecutablePath $InstallDir) })
        if (-not $left.Count) { return }
        if ((Get-Date) -ge $deadline) { break }
        Start-Sleep -Seconds 1
    }
    foreach ($p in $left) {
        Write-Log "Stopping $($p.Name) (process $($p.ProcessId)), which runs from the installation."
        Stop-Process -Id $p.ProcessId -Force -ErrorAction SilentlyContinue
        if (-not (Wait-ProcessExit $p.ProcessId 10)) { throw "$($p.Name) (process $($p.ProcessId)) didn't exit." }
    }
}

# Shuts down running VMs and AppSandbox. Returns the arguments AppSandbox was running
# with, or $null if it wasn't running.
function Stop-AppSandbox([string]$InstallDir) {
    $procs = Get-AppSandboxProcess
    if (-not $procs.Count) {
        Write-Log 'AppSandbox is not running.'
        Stop-InstallProcesses $InstallDir
        return $null
    }
    $arguments = Get-CommandLineArguments $procs[0].CommandLine
    $api = Get-ApiEndpoint
    $apiProc = if ($api) { $procs | Where-Object { $_.ProcessId -eq [int]$api.pid } | Select-Object -First 1 }
    if ($apiProc -and (Test-Api $api)) {
        $arguments = Get-CommandLineArguments $apiProc.CommandLine
        Stop-Guests $api
        Write-Log 'Shutting down AppSandbox.'
        $r = Invoke-AsbApi $api 'POST' '/shutdown' @{}
        if ($r.Status -ne 200) { throw "AppSandbox refused to shut down. $(Get-ApiError $r)" }
        if (-not (Wait-ProcessExit $apiProc.ProcessId 60)) { throw 'AppSandbox did not exit within 60 seconds of being asked to shut down.' }
    }
    # Without the API, closing the window is still safe: AppSandbox only exits that way
    # when no VMs are running.
    foreach ($p in Get-AppSandboxProcess) {
        $proc = Get-Process -Id $p.ProcessId -ErrorAction SilentlyContinue
        if (-not $proc) { continue }
        if ($proc.MainWindowHandle -eq [IntPtr]::Zero) {
            throw "AppSandbox (process $($p.ProcessId)) is running, but its local API isn't reachable and it has no window to close. Close AppSandbox, then run the script again."
        }
        Write-Log "AppSandbox's local API isn't reachable, so closing its window (process $($p.ProcessId))."
        [void]$proc.CloseMainWindow()
        if (-not (Wait-ProcessExit $p.ProcessId 30)) {
            throw "AppSandbox (process $($p.ProcessId)) didn't exit when its window was closed. It probably has VMs running, and the script couldn't shut them down without the local API. Close AppSandbox, then run the script again."
        }
    }
    Write-Log 'AppSandbox has exited.'
    Stop-InstallProcesses $InstallDir
    $arguments
}

# Starts AppSandbox and returns its local API endpoint once the API answers.
function Start-AppSandbox([string]$InstallDir, [string]$Arguments) {
    $start = @{ FilePath = (Join-Path $InstallDir 'AppSandbox.exe'); WorkingDirectory = $InstallDir; WindowStyle = 'Normal'; PassThru = $true }
    if ($Arguments) { $start.ArgumentList = $Arguments }
    $proc = Start-Process @start
    $with = if ($Arguments) { " with: $Arguments" } else { '' }
    Write-Log "Started AppSandbox (process $($proc.Id))$with."
    $deadline = (Get-Date).AddSeconds(90)
    while ((Get-Date) -lt $deadline) {
        if ($proc.HasExited) { throw "AppSandbox exited right after it started (exit code $($proc.ExitCode))." }
        $api = Get-ApiEndpoint
        if ($api -and [int]$api.pid -eq $proc.Id -and (Test-Api $api)) {
            Write-Log "AppSandbox $($api.version) is running, and its local API is ready."
            return $api
        }
        Start-Sleep -Seconds 1
    }
    throw "AppSandbox is running, but its local API didn't respond within 90 seconds. It may be showing its prerequisites screen."
}

# ------------------------------------------------------------- guest updates

function Get-Vm($Api, [string]$Id) {
    $r = Invoke-AsbApi $Api 'GET' "/vm-ids/$Id"
    if ($r.Status -ne 200) { throw "Couldn't read the VM's status. $(Get-ApiError $r)" }
    $r.Body
}

function Start-Guest($Api, $Vm) {
    $r = Invoke-AsbApi $Api 'POST' "/vm-ids/$($Vm.id)/start" @{ openDisplay = $false }
    if ($r.Status -ge 300) { throw "Couldn't start the VM. $(Get-ApiError $r)" }
    Write-Log 'Started the VM. Waiting for its guest agent.'
    $deadline = (Get-Date).AddSeconds($GuestBootTimeoutSeconds)
    $seenRunning = $false
    while ($true) {
        Start-Sleep -Seconds 3
        $s = Get-Vm $Api $Vm.id
        if ($s.running) { $seenRunning = $true }
        if ($s.state -eq 'online' -and $s.agentOnline) { Write-Log 'The guest agent is online.'; return }
        if ($seenRunning -and -not $s.running) { throw 'The VM stopped while it was starting.' }
        if ((Get-Date) -ge $deadline) {
            throw "The guest agent didn't come online within $GuestBootTimeoutSeconds seconds (state: $($s.state))."
        }
    }
}

function Invoke-GuestUpdate($Api, $Vm) {
    $r = Invoke-AsbApi $Api 'POST' "/vm-ids/$($Vm.id)/guestUpdate" @{}
    if ($r.Status -eq 200 -and $r.Body.upToDate) {
        Write-Log "The Guest Add-on is already up to date (package $($r.Body.packageId))."
        return
    }
    if ($r.Status -ne 202) { throw (Get-ApiError $r) }
    Write-Log "Installing Guest Add-on package $($r.Body.packageId)."
    $deadline = (Get-Date).AddSeconds($GuestUpdateTimeoutSeconds)
    $lastState = ''
    while ($true) {
        Start-Sleep -Seconds 2
        $u = (Get-Vm $Api $Vm.id).guestUpdate
        if ($u.state -ne $lastState) { Write-Log "  $($u.state)"; $lastState = $u.state }
        if ($u.state -eq 'succeeded') {
            Write-Log "The Guest Add-on was updated$(if ($u.message) { " ($($u.message))" })."
            return
        }
        if ($u.state -eq 'failed') { throw "The Guest Add-on update failed: $($u.message)" }
        if ((Get-Date) -ge $deadline) {
            throw "The Guest Add-on update didn't finish within $GuestUpdateTimeoutSeconds seconds (state: $($u.state))."
        }
    }
}

# Shuts a guest down gracefully. The agent may still be restarting after an update,
# so the request is retried for a minute.
function Stop-Guest($Api, $Vm) {
    $s = Get-Vm $Api $Vm.id
    if (-not $s.running) { return }
    $deadline = (Get-Date).AddSeconds(60)
    while ($true) {
        $r = Invoke-AsbApi $Api 'POST' "/vm-ids/$($Vm.id)/shutdown" @{}
        if ($r.Status -lt 300) { break }
        if ((Get-Date) -ge $deadline) { throw "Couldn't shut down the VM. $(Get-ApiError $r)" }
        Start-Sleep -Seconds 3
    }
    Write-Log 'Shutting down the VM.'
    $deadline = (Get-Date).AddSeconds($GuestShutdownTimeoutSeconds)
    while ((Get-Vm $Api $Vm.id).running) {
        if ((Get-Date) -ge $deadline) { throw "The VM didn't power off within $GuestShutdownTimeoutSeconds seconds." }
        Start-Sleep -Seconds 2
    }
    Write-Log 'The VM is powered off.'
}

# Boots each Windows VM in turn, updates its Guest Add-on, and shuts it down again.
function Update-Guests($Api) {
    $vms = @(Get-Vms $Api | Where-Object { $_.osType -like 'windows*' -and $_.installComplete })
    if (-not $vms.Count) { Write-Log 'There are no Windows VMs to update.'; return }
    $failed = New-Object System.Collections.Generic.List[string]
    foreach ($vm in $vms) {
        Write-Log "Updating the Guest Add-on in '$($vm.name)'" 'Step'
        try {
            Start-Guest $Api $vm
            Invoke-GuestUpdate $Api $vm
        } catch {
            Write-Log "'$($vm.name)': $($_.Exception.Message)" 'Error'
            $failed.Add($vm.name)
        }
        try { Stop-Guest $Api $vm }
        catch {
            Write-Log "'$($vm.name)': $($_.Exception.Message) It's still running." 'Error'
            if (-not $failed.Contains($vm.name)) { $failed.Add($vm.name) }
        }
    }
    if ($failed.Count) { throw "The Guest Add-on wasn't updated in: $($failed -join ', '). The host installation was updated." }
}

# ------------------------------------------------------------------------ main

# Dot-sourcing the script only loads its functions.
if ($MyInvocation.InvocationName -eq '.') { return }

if (-not (Test-Administrator)) { exit (Invoke-Elevated) }

if ($ParentProcessId) { $script:EchoToHost = $false }   # the caller shows the log
if (-not $RunDirectory) { $RunDirectory = New-RunDirectory }
$logPath = Join-Path $RunDirectory 'update.log'
$logStream = New-Object IO.FileStream($logPath, [IO.FileMode]::Append, [IO.FileAccess]::Write, [IO.FileShare]::ReadWrite)
$script:LogWriter = New-Object IO.StreamWriter($logStream, (New-Object Text.UTF8Encoding($false)))
$script:LogWriter.AutoFlush = $true

$exitCode = 0
try {
    Write-Log $(if ($InstallDirectory) { 'Checking the installation folder' } else { 'Checking LOCAL_INSTALL' }) 'Step'
    $install = Resolve-InstallDirectory
    $installKind = if ($install.IsNew) { 'new installation' } else { 'existing installation' }
    Write-Log "Installing to $($install.Path) ($installKind)."

    $platform = Get-HostPlatform
    $binDir = Join-Path $script:Repo ('bin\' + $(if ($platform -eq 'ARM64') { 'Release-ARM64' } else { 'Release' }))
    $fromBin = @(Get-AppSandboxProcess | Where-Object { Test-PathWithin $_.ExecutablePath $binDir })
    if ($fromBin.Count) {
        throw "AppSandbox is running from the build output folder ($binDir), which the build overwrites. Close it, then run the script again."
    }

    $script:Stage = 'build'
    if ($SkipBuild) {
        Write-Log "Using the existing build in $binDir (-SkipBuild)." 'Step'
    } else {
        Write-Log "Building AppSandbox (Release|$platform)" 'Step'
        Invoke-Build $platform $binDir
    }
    $plan = Get-InstallPlan $binDir $install.Path
    Write-Log "$($plan.Count) files to install."

    Assert-NotCancelled
    Write-Log 'Closing AppSandbox' 'Step'
    $script:Stage = 'stop'
    $arguments = Stop-AppSandbox $install.Path

    Write-Log "Updating $($install.Path)" 'Step'
    $script:Stage = 'copy'
    Update-Install $plan $install.Path $RunDirectory

    Write-Log 'Starting AppSandbox' 'Step'
    $script:Stage = 'start'
    $api = Start-AppSandbox $install.Path $arguments

    $script:Stage = 'guests'
    if ($SkipGuests) { Write-Log 'Skipping the Guest Add-on updates (-SkipGuests).' }
    else { Update-Guests $api }

    Write-Log "Done. Log: $logPath" 'Step'
} catch {
    $exitCode = 1
    Write-Log $_.Exception.Message 'Error'
    if ($script:Stage -eq 'copy') {
        Write-Log "The installation may be partly updated. Run the script again, or restore the files in $RunDirectory\backup." 'Error'
    } elseif ($script:Stage -eq 'start') {
        Write-Log "The installation was updated, but AppSandbox didn't start properly. Start $($install.Path)\AppSandbox.exe yourself, then run the script with -SkipBuild to update the guests." 'Error'
    }
} finally {
    $script:LogWriter.Dispose()
}
exit $exitCode
