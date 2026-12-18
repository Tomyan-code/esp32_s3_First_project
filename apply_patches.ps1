$ErrorActionPreference = "Stop"

$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$srcRoot = Join-Path $root "patches\managed_components"
$dstRoot = Join-Path $root "managed_components"

if (-not (Test-Path $srcRoot)) {
    Write-Error "Patch directory not found: $srcRoot"
    exit 1
}

if (-not (Test-Path (Join-Path $dstRoot "espressif__esp_xiaozhi"))) {
    Write-Host "managed_components 尚未生成，请先在项目根目录执行: idf.py reconfigure"
    exit 1
}

$count = 0
Get-ChildItem $srcRoot -Recurse -File | ForEach-Object {
    $rel = $_.FullName.Substring($srcRoot.Length).TrimStart([char[]]@('\', '/'))
    $target = Join-Path $dstRoot $rel
    New-Item -ItemType Directory -Path (Split-Path $target -Parent) -Force | Out-Null
    Copy-Item $_.FullName $target -Force
    $count++
}

Write-Host "Applied $count managed-component patch files."
