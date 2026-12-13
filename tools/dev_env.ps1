# 为当前 PowerShell 会话设置 RadRay 开发运行库搜索路径：DXC fork。
# 需要 dot-source 才会作用于当前终端，例如：
#   . tools/dev_env.ps1 -Triplet windows-x64-clangcl -Config Debug
# 优先采用 -DxcRoot，其次采用构建缓存中的 RADRAY_DXC_ROOT，最后使用默认 SDK。
param(
    [Parameter(Mandatory)]
    [ValidateSet('windows-x64-msvc', 'windows-x64-clangcl')]
    [string]$Triplet,
    [Parameter(Mandatory)]
    [ValidateSet('Debug', 'Release')]
    [string]$Config,
    [string]$DxcRoot
)

$sdkRoot = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..\SDKs'))
if (-not $DxcRoot) {
    $cache = Join-Path $PSScriptRoot "..\build\$Triplet\$Config\CMakeCache.txt"
    if (Test-Path -LiteralPath $cache) {
        $selected = Select-String -LiteralPath $cache -Pattern '^RADRAY_DXC_ROOT:[^=]+=(.+)$'
        if ($selected) { $DxcRoot = $selected.Matches[0].Groups[1].Value }
    }
}
if (-not $DxcRoot) { $DxcRoot = Join-Path $sdkRoot 'radray_dxc\extracted' }
$entries = @($ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath((Join-Path $DxcRoot 'bin')))

$kept = $env:PATH -split ';' | Where-Object {
    $_ -and $_ -notin $entries -and -not $_.StartsWith((Join-Path $sdkRoot 'radray_dxc'), [StringComparison]::OrdinalIgnoreCase)
}
$present = $entries | Where-Object { Test-Path -LiteralPath $_ }
foreach ($missing in $entries | Where-Object { -not (Test-Path -LiteralPath $_) }) {
    Write-Warning "Runtime directory not found: $missing"
}
$env:PATH = (@($present) + @($kept)) -join ';'
Write-Host "RadRay runtime paths ($Triplet/$Config):"
$present | ForEach-Object { Write-Host "  $_" }
