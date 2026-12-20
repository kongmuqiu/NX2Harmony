# Drive Mario Kart World on the phone through the shell's on-screen racing layout (GameProfile.ets ACTION_KEYS on a
# 2848x1320 landscape panel), with the system's touch injector: uinput -T moves up to three fingers at once and can keep
# them down (-k, at most 60 s), so a race can hold 加速 while steering. Coordinates are the layout's key centres in
# panel pixels (PhoneControls.ets; the preview the shell review drew); check them on a screenshot if the panel differs.
#   native-harmonyos\mkw\play.ps1 -Seq 'A,WAIT2,A,B'           taps (a key held -Hold ms)
#   native-harmonyos\mkw\play.ps1 -Seq 'DRIVE8,LEFT3,DRIFTL3'   race moves, seconds after the name:
#     DRIVE<s>   hold 加速            LEFT<s> / RIGHT<s>  加速 + steer
#     DRIFTL<s> / DRIFTR<s>  加速 + 漂移 + steer (the drift key sends A+R)   BRAKE<s>  hold 刹车
#     STICKL / STICKR / STICKU / STICKD   push the stick that way briefly (menus)       WAIT<s>
#   -Shot <name>: a screenshot after the sequence into artifacts\runs\<Run>\<name>.jpeg
param([Parameter(Mandatory = $true)][string]$Seq, [double]$Gap = 1.0, [int]$Hold = 150, [string]$Run = 'mkw-play',
      [string]$Shot = '')
. "$PSScriptRoot\..\ohos_env.ps1"
$at = @{
    'A' = @(2620, 924); 'DRIFT' = @(2305, 766); 'B' = @(2056, 1188); 'ZL' = @(2632, 569); 'X' = @(2249, 435)
    'R' = @(1993, 977); 'PLUS' = @(1737, 112); 'MENU' = @(1422, 55); 'L' = @(242, 660)
}
$stick = @(427, 1042); $push = 170
function Fingers([int]$ms, [object[]]$moves) {
    # moves: @(x1, y1, x2, y2) per finger; each finger goes there in 120 ms and stays $ms
    $spec = ($moves | ForEach-Object { $_ -join ' ' }) -join ' '
    $null = & $hdc @d shell "uinput -T -m $spec -k $ms 120"
}
foreach ($k in $Seq.Split(',')) {
    $k = $k.Trim().ToUpper(); if (-not $k) { continue }
    if ($k -match '^WAIT(\d+(\.\d+)?)$') { Start-Sleep -Seconds ([double]$Matches[1]); continue }
    if ($k -match '^(DRIVE|LEFT|RIGHT|DRIFTL|DRIFTR|BRAKE)(\d+(\.\d+)?)$') {
        $ms = [int]([double]$Matches[2] * 1000); $a = $at['A']; $dr = $at['DRIFT']
        $left = @($stick[0], $stick[1], ($stick[0] - $push), $stick[1]); $right = @($stick[0], $stick[1], ($stick[0] + $push), $stick[1])
        switch ($Matches[1]) {
            'DRIVE'  { Fingers $ms @(, @($a[0], $a[1], $a[0], $a[1])) }
            'LEFT'   { Fingers $ms @(@($a[0], $a[1], $a[0], $a[1]), $left) }
            'RIGHT'  { Fingers $ms @(@($a[0], $a[1], $a[0], $a[1]), $right) }
            'DRIFTL' { Fingers $ms @(@($dr[0], $dr[1], $dr[0], $dr[1]), $left) }
            'DRIFTR' { Fingers $ms @(@($dr[0], $dr[1], $dr[0], $dr[1]), $right) }
            'BRAKE'  { $b = $at['B']; Fingers $ms @(, @($b[0], $b[1], $b[0], $b[1])) }
        }
        "$k"; continue
    }
    $dir = @{ 'STICKL' = @(-1, 0); 'STICKR' = @(1, 0); 'STICKU' = @(0, -1); 'STICKD' = @(0, 1) }[$k]
    if ($dir) {
        Fingers 250 @(, @($stick[0], $stick[1], ($stick[0] + $push * $dir[0]), ($stick[1] + $push * $dir[1])))
        "$k"; Start-Sleep -Seconds $Gap; continue
    }
    if ($k.Contains('+')) {   # a chord: up to three keys held together, e.g. L+R
        $moves = @($k.Split('+') | ForEach-Object { $q = $at[$_]; if (-not $q) { throw "unknown key $_" }; , @($q[0], $q[1], $q[0], $q[1]) })
        Fingers ([math]::Max($Hold, 300)) $moves
        "$k"; Start-Sleep -Seconds $Gap; continue
    }
    $p = $at[$k]; if (-not $p) { throw "unknown key $k" }
    Fingers $Hold @(, @($p[0], $p[1], $p[0], $p[1]))
    "$k"; Start-Sleep -Seconds $Gap
}
if ($Shot) {
    $dir = Join-Path $runs $Run; New-Item -ItemType Directory -Force $dir | Out-Null
    $null = & $hdc @d shell "snapshot_display -f /data/local/tmp/mkw-$Shot.jpeg"
    $null = & $hdc @d file recv "/data/local/tmp/mkw-$Shot.jpeg" (Join-Path $dir "$Shot.jpeg")
    "shot: $(Join-Path $dir "$Shot.jpeg")"
}
