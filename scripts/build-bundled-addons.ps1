# Builds the add-ons that ship with Ombra into build\bundled-addons\<id>\ (addon.json and the exe),
# from a pinned commit of https://github.com/Zyrecx/ombra-addons. package.ps1 runs it.
# To ship a newer one: push it there, then change $commit.
$ErrorActionPreference = 'Stop'
$root   = Split-Path $PSScriptRoot
$repo   = 'https://github.com/Zyrecx/ombra-addons'
$commit = 'dab5f303364bc5f9383e3dafe5c6ceb70eda6c02'
$ids    = @('game-events')  # each its CMake target, folder and exe name
$source = Join-Path $root 'build\ombra-addons'
$stage  = Join-Path $root 'build\bundled-addons'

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
    Copy-Item (Join-Path $source "$id\addon.json"), (Join-Path $dir "$id\$id.exe") $to
}
Write-Host "bundled add-ons: $($ids -join ', ') from $($commit.Substring(0, 7))"
