# Install the Mynah extension for VS Code on Windows for the current user.
# Usage: powershell -ExecutionPolicy Bypass -File install-vscode.ps1 [extensions-folder]
#        default: %USERPROFILE%\.vscode\extensions
# Restart VS Code afterwards.
param([string]$TargetDir = "$env:USERPROFILE\.vscode\extensions")

$source = Join-Path $PSScriptRoot "..\vscode"
$package = Join-Path $source "package.json"
if (-not (Test-Path $package)) { Write-Output "Extension files not found: $source"; exit 1 }

$version = (Get-Content $package -Raw | ConvertFrom-Json).version
$target = Join-Path $TargetDir "sogwon.mynah-$version"

New-Item -ItemType Directory -Path $TargetDir -Force | Out-Null
Get-ChildItem -Path $TargetDir -Filter "sogwon.myna*-*" -ErrorAction SilentlyContinue | Where-Object { $_.Name -match "^sogwon\.mynah?-" } | Remove-Item -Recurse -Force
Copy-Item -Path $source -Destination $target -Recurse

# VS Code keeps its own list of installed extensions. After an upgrade, its entry would
# still point to the folder removed above, so point it to the new one.
# (.NET calls rather than Get-Content/Set-Content, to keep the file UTF-8 without a BOM.)
$list = Join-Path (Resolve-Path -LiteralPath $TargetDir).ProviderPath "extensions.json"
if (Test-Path -LiteralPath $list) {
  $old = [IO.File]::ReadAllText($list)
  $new = $old -replace '("id": *"sogwon\.mynah"[^}]*}, *"version": *")[^"]*"', ('${1}' + $version + '"')
  $new = $new -replace 'sogwon\.mynah-[0-9][0-9A-Za-z.-]*', "sogwon.mynah-$version"
  if ($new -cne $old) { [IO.File]::WriteAllText($list, $new) }
}

Write-Output "Installed: $target"
Write-Output "Restart VS Code to use it."
