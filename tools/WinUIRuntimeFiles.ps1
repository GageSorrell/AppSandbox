function Get-AppSandboxWinUIRuntimeFiles([string]$BinDir) {
    $fileList = Join-Path $BinDir 'winui-runtime-files.txt'
    $files = @(Get-Content -LiteralPath $fileList -ErrorAction Stop | Where-Object { $_ })
    if ('Microsoft.WindowsAppRuntime.dll' -notin $files -or 'Microsoft.UI.Xaml.dll' -notin $files) {
        throw "The WinUI runtime file list is incomplete ($fileList)."
    }
    foreach ($relative in $files) {
        $source = Join-Path $BinDir $relative
        if (-not (Test-Path -LiteralPath $source -PathType Leaf)) {
            throw "Missing WinUI runtime file $source."
        }
        [pscustomobject]@{ Source = $source; Relative = $relative }
    }
}

function Copy-AppSandboxWinUIRuntimeFiles($Files, [string]$Destination) {
    foreach ($file in $Files) {
        $target = Join-Path $Destination $file.Relative
        New-Item -ItemType Directory -Force -Path (Split-Path -Parent $target) | Out-Null
        Copy-Item -LiteralPath $file.Source -Destination $target -Force
    }
}
