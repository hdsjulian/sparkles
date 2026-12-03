# Which Pi this is: zero2w (headless, the web ui built on the mac and shipped) or
# pi5 (kiosk and display, builds its own web ui). push_to_pi.sh passes its
# PI_MODEL setting; run by hand, the board says itself. Sourced by setup.sh, its
# steps and update.sh.

PI_BOARD="$(tr -d '\0' 2>/dev/null < /proc/device-tree/model || true)"
case "$PI_BOARD" in
    *"Zero 2"*) PI_SEEN=zero2w ;;
    *"Pi 5"*)   PI_SEEN=pi5 ;;
    *)          PI_SEEN="" ;;
esac
PI_MODEL="${PI_MODEL:-$PI_SEEN}"
if [ "$PI_MODEL" != zero2w ] && [ "$PI_MODEL" != pi5 ]; then
    echo "FAILED: PI_MODEL has to be zero2w or pi5${PI_MODEL:+, not $PI_MODEL}${PI_BOARD:+ (this is a $PI_BOARD)}"
    exit 1
fi
# set up headless, a Pi 5 loses its screen
if [ -n "$PI_SEEN" ] && [ "$PI_SEEN" != "$PI_MODEL" ]; then
    echo "FAILED: PI_MODEL is $PI_MODEL, but this is a $PI_BOARD"
    exit 1
fi
export PI_MODEL
