# ============================================================================
# gen_web_manifest.ps1
# Scans web/**/*.gz and emits web/manifest.json for the SunBox remote web-UI
# hot-update feature. The device fetches this manifest over HTTP, compares the
# version, and re-downloads the gzip assets into RAM (replacing the built-in UI).
#
# Each entry maps a request PATH to an absolute download URL:
#   BaseUrl + "/" + relative-gz-path
# e.g.  web/index.html.gz        -> path "/"        url "<base>/index.html.gz"
#       web/assets/index-x.css.gz -> path "/assets/index-x.css"
#                                    url "<base>/assets/index-x.css.gz"
#
# The hosting server must serve the web/ directory tree (including manifest.json
# and all *.gz) at <BaseUrl>. Any static HTTP host works (nginx, GitHub Pages,
# object storage, or even python -m http.server on a LAN machine).
#
# Usage:
#   powershell tools/gen_web_manifest.ps1 -BaseUrl http://192.168.1.50/sunbox
#   powershell tools/gen_web_manifest.ps1 -BaseUrl http://host/sunbox -Version 20260702-1
#
# Path mapping MUST match tools/gen_web_assets.ps1 (web/ is the web root,
# .gz suffix stripped, index.html -> "/").
# Note: pure ASCII on purpose - Windows PowerShell 5.1 reads BOM-less UTF-8
#       files as GBK, which corrupts non-ASCII and breaks parsing.
# ============================================================================
param(
  [Parameter(Mandatory = $true)][string]$BaseUrl,
  [string]$Version = ""
)
$ErrorActionPreference = "Stop"

$root   = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$webDir = Join-Path $root "web"
$outFile = Join-Path $webDir "manifest.json"

if (-not (Test-Path $webDir)) {
  Write-Host "[err] web dir not found: $webDir" -ForegroundColor Red
  exit 1
}

$base = $BaseUrl.TrimEnd('/')
if ([string]::IsNullOrEmpty($Version)) {
  $Version = (Get-Date).ToString("yyyyMMddHHmm")
}

$gzFiles = Get-ChildItem -Path $webDir -Recurse -Filter "*.gz" -File | Sort-Object FullName
if ($gzFiles.Count -eq 0) {
  Write-Host "[err] no .gz files under web/, compress and place them first" -ForegroundColor Red
  exit 1
}

# Same path mapping as gen_web_assets.ps1
function Get-UrlPath($file) {
  $rel = $file.FullName.Substring($webDir.Length).Replace('\','/').TrimStart('/')
  $rel = $rel -replace '\.gz$',''
  if ($rel -match '^index\.html?$') { return "/" }
  return "/" + $rel
}

$entries = @()
foreach ($file in $gzFiles) {
  $bytes = [System.IO.File]::ReadAllBytes($file.FullName)

  # sha256 over the gzip bytes (device verifies the same bytes it downloads)
  $sha = [System.Security.Cryptography.SHA256]::Create()
  $hash = $sha.ComputeHash($bytes)
  $sha.Dispose()
  $hex = ($hash | ForEach-Object { $_.ToString("x2") }) -join ''

  $path = Get-UrlPath $file
  $rel  = $file.FullName.Substring($webDir.Length).Replace('\','/').TrimStart('/')
  $url  = "$base/$rel"

  $entries += [PSCustomObject]@{
    path     = $path
    url      = $url
    size     = $bytes.Length
    sha256   = $hex
    encoding = "gzip"
  }

  Write-Host ("[ok] {0,-40} -> {1} ({2} bytes)" -f $path, $url, $bytes.Length) -ForegroundColor Green
}

# Build manifest.json deterministically (ASCII, stable key order).
$sb = New-Object System.Text.StringBuilder
[void]$sb.AppendLine("{")
[void]$sb.AppendLine('  "version": "' + $Version + '",')
[void]$sb.AppendLine('  "assets": [')
for ($i = 0; $i -lt $entries.Count; $i++) {
  $e = $entries[$i]
  $comma = if ($i -lt $entries.Count - 1) { "," } else { "" }
  [void]$sb.AppendLine('    {')
  [void]$sb.AppendLine('      "path": "' + $e.path + '",')
  [void]$sb.AppendLine('      "url": "' + $e.url + '",')
  [void]$sb.AppendLine('      "size": ' + $e.size + ',')
  [void]$sb.AppendLine('      "sha256": "' + $e.sha256 + '",')
  [void]$sb.AppendLine('      "encoding": "' + $e.encoding + '"')
  [void]$sb.AppendLine('    }' + $comma)
}
[void]$sb.AppendLine('  ]')
[void]$sb.AppendLine('}')

[System.IO.File]::WriteAllText($outFile, $sb.ToString())

$total = ($entries | Measure-Object -Property size -Sum).Sum
Write-Host ""
Write-Host ("Generated: {0}" -f $outFile) -ForegroundColor Cyan
Write-Host ("Version: {0}, assets: {1}, total {2} bytes (~{3} KB)" -f $Version, $entries.Count, $total, [math]::Round($total/1024,1)) -ForegroundColor Cyan
Write-Host "Next: host the web/ directory (incl. manifest.json and all *.gz) at $base" -ForegroundColor Cyan
