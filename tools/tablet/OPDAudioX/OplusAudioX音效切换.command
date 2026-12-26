#!/bin/zsh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# 双击打开原生 macOS 图形弹窗，在线热切换 OplusAudioX 音效模式 / 旁路对比 / 输出设备
CTL="/usr/local/bin/opd-audiox-ctl"

while true; do
    STATUS="$($CTL status 2>/dev/null || echo '未运行')"
    CUR_SCENE="$(echo "$STATUS" | awk -F= '/^scene=/{print $2}')"
    CUR_BYP="$(echo "$STATUS" | awk -F= '/^bypass=/{print $2}')"
    CUR_LVL="$(echo "$STATUS" | awk -F= '/^vol_lvl=/{print $2}')"
    CUR_RUN="$(echo "$STATUS" | awk -F= '/^io_running=/{print $2}')"

    [[ "$CUR_BYP" == "1" ]] && BYP_TXT="已旁路(关闭音效)" || BYP_TXT="音效开启中"
    [[ "$CUR_RUN" == "1" ]] && RUN_TXT="播放中" || RUN_TXT="空闲"

    CHOICE=$(/usr/bin/osascript <<APPLESCRIPT
set promptText to "当前状态：模式=${CUR_SCENE:-unknown} ｜ ${BYP_TXT} ｜ 音量档=lvl${CUR_LVL:-?} ｜ ${RUN_TXT}" & return & "请选择要切换的 OplusAudioX 音效（实时生效，无需停止播放）："
set opts to {¬
    "1. 音乐模式 (Music)", ¬
    "2. 电影模式 (Movie - 影院空间声场)", ¬
    "3. 通用模式 (Common)", ¬
    "4. 游戏模式 1 (Game1)", ¬
    "5. 游戏模式 2 (Game2)", ¬
    "6. 人声模式 (Voice)", ¬
    "7. 旁路对比：关闭音效 (Bypass ON)", ¬
    "8. 旁路对比：恢复音效 (Bypass OFF)", ¬
    "9. 切回原生直通扬声器 (停用 AudioX 虚拟设备)", ¬
    "10. 切到 OplusAudioX 虚拟扬声器 (启用 AudioX)"}
set picked to choose from list opts with title "OPPO Pad Mini — OplusAudioX 音效切换" with prompt promptText OK button name "切换" cancel button name "关闭"
if picked is false then
    return "CANCEL"
else
    return item 1 of picked
end if
APPLESCRIPT
)

    case "$CHOICE" in
        1.*)  $CTL bypass off >/dev/null; $CTL scene music ;;
        2.*)  $CTL bypass off >/dev/null; $CTL scene movie ;;
        3.*)  $CTL bypass off >/dev/null; $CTL scene common ;;
        4.*)  $CTL bypass off >/dev/null; $CTL scene game1 ;;
        5.*)  $CTL bypass off >/dev/null; $CTL scene game2 ;;
        6.*)  $CTL bypass off >/dev/null; $CTL scene voice ;;
        7.*)  $CTL bypass on ;;
        8.*)  $CTL bypass off ;;
        9.*)  $CTL select-raw ;;
        10.*) $CTL select-audiox ;;
        *)    break ;;
    esac
    sleep 0.3
done
