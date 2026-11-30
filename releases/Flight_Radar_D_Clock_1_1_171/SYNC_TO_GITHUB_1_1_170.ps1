# Публикация прошивки в репозиторий GitHub (ветка release/<версия>).
# Лежит рядом с папкой прошивки Flight_Radar_D_Clock_1_1_NNN.
param(
  [string]$RepoUrl = "https://github.com/alisatsyplyarova-art/Flight_Radar_D_Clock_.git",
  [string]$WorkDir = "$env:USERPROFILE\Desktop\fr_github_push"
)

$ErrorActionPreference = "Stop"

if (-not (Get-Command git -ErrorAction SilentlyContinue)) { throw "Git не установлен" }

# Находим папку прошивки рядом со скриптом
$fw = Get-ChildItem -Path $PSScriptRoot -Directory | Where-Object { $_.Name -match '^Flight_Radar_D_Clock_1_1_\d+$' } | Select-Object -First 1
if (-not $fw) { throw "Рядом со скриптом не найдена папка Flight_Radar_D_Clock_1_1_NNN" }
$version = $fw.Name -replace '^Flight_Radar_D_Clock_', ''   # например 1_1_156
$versionDotted = $version -replace '_', '.'                  # например 1.1.156
$Branch = "release/$versionDotted"

# Предупреждение: блок fr24-rest в публикации
$rest = Select-String -Path (Join-Path $fw.FullName "*.ino") -Pattern "fetchFr24RestTest" -Quiet
if ($rest) { Write-Warning "В прошивке есть блок fr24-rest. Репозиторий должен оставаться приватным." }

if (Test-Path $WorkDir) { Remove-Item $WorkDir -Recurse -Force }
git clone $RepoUrl $WorkDir
Set-Location $WorkDir

git checkout -b $Branch

# Отдельная папка с версией: releases/Flight_Radar_D_Clock_<версия>
$target = Join-Path $WorkDir ("releases\" + $fw.Name)
if (Test-Path $target) { Remove-Item $target -Recurse -Force }
New-Item -ItemType Directory -Path $target -Force | Out-Null
Copy-Item -Path (Join-Path $fw.FullName "*") -Destination $target -Recurse -Force

git add -A
if (-not (git status --porcelain)) { Write-Host "Изменений нет"; return }

git commit -m "Firmware $versionDotted" -m "Публикация папки $($fw.Name) в releases/. Не проверено на плате." -m "Co-Authored-By: Claude Haiku 5.5 <noreply@anthropic.com>"

git push -u origin $Branch
Write-Host "Готово: releases/$($fw.Name) в ветке $Branch."
