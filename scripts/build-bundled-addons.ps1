# Builds the add-ons that ship with Ombra into build\bundled-addons\<id>\ (addon.json, its icon and the exe),
# from a pinned commit of https://github.com/Zyrecx/ombra-addons. package.ps1 runs it.
# To ship a newer one: push it there, then change $commit.
$ErrorActionPreference = 'Stop'
$root   = Split-Path $PSScriptRoot
$repo   = 'https://github.com/Zyrecx/ombra-addons'
$commit = '423ddda9f137e3042ed1db61df7b90e9fdf9a800'
$ids    = @('game-events')  # each its CMake target, folder and exe name
$source = Join-Path $root 'build\ombra-addons'
$stage  = Join-Path $root 'build\bundled-addons'

# Thai text for the bundled manifests: the upstream ones only carry pt-BR, ru and zh-CN.
# Merged into the staged copy below, so the pinned source stays as fetched.
$thai = @{
    'game-events' = @'
{
  "name": "อีเวนต์เกม",
  "description": "ทำเครื่องหมายการฆ่า การตาย และการชนะของคุณในสิ่งที่คุณบันทึก และบันทึกคลิปช่วงสำคัญๆ ให้ได้ ตอนนี้รองรับ Counter-Strike 2",
  "settings": {
    "cs2_kill": { "title": "ฆ่า" },
    "cs2_3k": { "title": "3K" },
    "cs2_4k": { "title": "4K" },
    "cs2_ace": { "title": "เอซ (5K)" },
    "cs2_death": { "title": "ตาย" },
    "cs2_assist": { "title": "แอสซิสต์" },
    "cs2_match": { "title": "ชนะหรือแพ้แมตช์" }
  },
  "game_settings": {
    "cs2.exe": { "description": "โหมดทำเครื่องหมายจะทำเครื่องหมายช่วงเวลาลงในสิ่งที่คุณบันทึก โหมดคลิปจะบันทึกเป็นคลิปด้วย จาก 10 วินาทีก่อนหน้า (สำหรับการฆ่า นับก่อนการฆ่าครั้งแรกของรอบ) ถึง 10 วินาทีหลัง" }
  }
}
'@
}

function Invoke-Checked([string]$What, [scriptblock]$Command) {
    & $Command
    if ($LASTEXITCODE -ne 0) { throw "$What failed ($LASTEXITCODE)" }
}

. (Join-Path $PSScriptRoot 'devenv.ps1')
if (-not (Test-Path (Join-Path $source '.git'))) { Invoke-Checked 'git init' { git init --quiet $source } }
$have = git -C $source rev-parse --verify --quiet HEAD
if ($have -ne $commit) { Invoke-Checked 'git fetch' { git -C $source fetch --quiet --depth 1 $repo $commit } }
# Undoes any edit to a tracked file; untracked ones stay (build\ among them).
Invoke-Checked 'git checkout' { git -C $source -c advice.detachedHead=false checkout --quiet --force $commit }

$dir = Join-Path $source 'build\Release'
Invoke-Checked 'cmake configure' { cmake -G Ninja -S $source -B $dir -DCMAKE_BUILD_TYPE=Release }
Invoke-Checked 'add-on build' { cmake --build $dir --target $ids }

if (Test-Path $stage) { Remove-Item -Recurse -Force $stage }
foreach ($id in $ids) {
    $to = Join-Path $stage $id
    New-Item -ItemType Directory -Force $to | Out-Null
    # The manifest from the source: the build copies it only when the exe is linked again.
    $manifest = Join-Path $source "$id\addon.json"
    Copy-Item $manifest, (Join-Path $dir "$id\$id.exe") $to
    if ($thai.ContainsKey($id)) {
        $staged = Join-Path $to 'addon.json'
        $json   = Get-Content -Raw -Encoding UTF8 $staged | ConvertFrom-Json
        if (-not $json.l10n) {
            $json | Add-Member -NotePropertyName 'l10n' -NotePropertyValue ([pscustomobject]@{})
        }
        $entry = $thai[$id] | ConvertFrom-Json
        $json.l10n | Add-Member -NotePropertyName 'th' -NotePropertyValue $entry -Force
        $text = ($json | ConvertTo-Json -Depth 20) -replace "`r?`n", "`r`n"
        [IO.File]::WriteAllText($staged, $text + "`r`n", (New-Object System.Text.UTF8Encoding($false)))
    }
    $icon = (Get-Content -Raw -Encoding UTF8 $manifest | ConvertFrom-Json).icon
    if ($icon) {
        New-Item -ItemType Directory -Force (Split-Path (Join-Path $to $icon)) | Out-Null
        Copy-Item (Join-Path $source "$id\$icon") (Join-Path $to $icon)
    }
}
Write-Host "bundled add-ons: $($ids -join ', ') from $($commit.Substring(0, 7))"
