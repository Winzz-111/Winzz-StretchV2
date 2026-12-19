#!/system/bin/sh
# Winzz Stretch target manager - exact package matching, validated input.
MODDIR=${0%/*}
CONF="$MODDIR/targets.conf"
[ -f "$CONF" ] || : > "$CONF"
chmod 644 "$CONF" 2>/dev/null
valid_pkg() { printf '%s' "$1" | grep -Eq '^[A-Za-z0-9_]+(\.[A-Za-z0-9_]+)+$'; }
valid_ratio() { case "$1" in 2:1|16:9|16:10|3:2|4:3|5:4|10:9|1:1|0:0|default) return 0;; *) return 1;; esac; }
case "$1" in
  list) cat "$CONF" ;;
  set)
    valid_pkg "$2" && valid_ratio "$3" || { echo 'error: package/ratio tidak valid'; exit 2; }
    TMP="$CONF.tmp"
    awk -v p="$2" '$1 != p { print }' "$CONF" > "$TMP" && mv "$TMP" "$CONF"
    printf '%s %s\n' "$2" "$3" >> "$CONF"
    chmod 644 "$CONF"
    am force-stop "$2" 2>/dev/null
    echo ok ;;
  del)
    valid_pkg "$2" || { echo 'error: package tidak valid'; exit 2; }
    TMP="$CONF.tmp"
    awk -v p="$2" '$1 != p { print }' "$CONF" > "$TMP" && mv "$TMP" "$CONF"
    chmod 644 "$CONF"
    am force-stop "$2" 2>/dev/null
    echo ok ;;
  reset) echo 'reset: tidak mengubah resolusi sistem';;
  info)
    echo "model=$(getprop ro.product.model)"
    echo "android=$(getprop ro.build.version.release)"
    echo "native=$(wm size | grep -i physical | sed 's/.*: *//')"
    [ -f "$MODDIR/zygisk/arm64-v8a.so" ] && echo 'zygisk=terpasang' || echo 'zygisk=TIDAK ADA (.so belum dibuild)' ;;
  apps) pm list packages -3 | sed 's/package://' | sort ;;
  fg) dumpsys window | grep -m1 mCurrentFocus | sed 's/.* \([a-zA-Z0-9_.]*\)\/.*/\1/' ;;
  log) logcat -d -s WinzzStretch 2>/dev/null | tail -n 30 ;;
  *) echo 'usage: list|set pkg ratio|del pkg|reset|info|apps|fg|log' ;;
esac
