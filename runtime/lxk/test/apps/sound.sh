# The sound card with stock software: alsa-utils through hw: and default (dmix, dsnoop), the mixer, two players at
# once, PipeWire + WirePlumber + pipewire-pulse, mpv. What reaches the host (lxkrun's WAV files in /tmp/lxwav, see
# apps.sh) must be the tone that was played. Without a sound card (--native in a container) there is nothing to do.
. "$(dirname "$0")/lib.sh"
[ -e /dev/snd/controlC0 ] || { ok "no sound card here: skipped"; finish; }
W=/tmp/lxwav
mark() { [ ! -d $W ] || M=$(python3 -I "$A/wavcheck.py" mark $W); }
# heard NAME SECONDS PEAK FREQ...: what was played since the last mark
heard() {
  n=$1; shift
  [ -d $W ] || return 0
  sleep 1
  is "$n" ok python3 -I "$A/wavcheck.py" check $W $M "$@"
}
tone() {  # tone FILE FREQ: 2 s, 44.1 kHz stereo, peak 12000
  python3 -I -c 'import array, math, sys, wave
w = wave.open(sys.argv[1], "wb"); w.setnchannels(2); w.setsampwidth(2); w.setframerate(44100); f = float(sys.argv[2])
w.writeframes(array.array("h", [int(12000 * math.sin(2 * math.pi * f * (i // 2) / 44100)) for i in range(176400)]).tobytes())' "$1" $2
}
tone a.wav 440; tone b.wav 1000

is cards ok sh -c 'aplay -l | grep -q "^card 0: Fairyland" && arecord -l | grep -q "^card 0:" && grep -q Fairyland /proc/asound/cards && echo ok'
is default-is-listed ok sh -c 'aplay -L | grep -q "^default$" && echo ok'
amixer -q sset Master 100% unmute 2>/dev/null

mark; is play-hw '' aplay -q -D hw:0 a.wav; heard hw-tone 2 12000 440
mark; is play-default '' aplay -q a.wav; heard default-tone 2 12000 440
mark; is play-mmap '' aplay -q -M a.wav; heard mmap-tone 2 12000 440
for d in hw:0 default; do
  mark; is speaker-test-$d ok sh -c "speaker-test -D $d -c 2 -r 48000 -t sine -f 600 -l 1 >st.log 2>&1 && echo ok || cat st.log"
  heard speaker-tone-$d - - 600
done

is mixer ok sh -c 'amixer sset Master 50% | grep -q "Playback 50 \[50%\] \[-25.00dB\] \[on\]" && echo ok || amixer'
mark; is play-half '' aplay -q a.wav; heard half-volume 2 675 440
amixer -q sset Master 100% mute
mark; is play-muted '' aplay -q a.wav; heard muted - 0
amixer -q sset Master 100% unmute

mark
is two-at-once ok sh -c 'aplay -q a.wav & p=$!; sleep 0.3; aplay -q b.wav || exit 1; wait $p && echo ok'
heard mixed - - 440 1000

is record '' arecord -q -d 1 -f S16_LE -r 48000 -c 2 rec.wav
is record-hw '' arecord -q -D hw:0 -d 1 -f S16_LE -r 44100 -c 2 rec2.wav
# lxkrun's microphone hears a 1 kHz triangle
[ ! -d $W ] || { is recorded ok python3 -I "$A/wavcheck.py" check rec.wav 0,0 1 8000 1000
  is recorded-hw ok python3 -I "$A/wavcheck.py" check rec2.wav 0,0 1 8000 1000; }

mark
is mpv ok sh -c 'mpv --no-config --ao=alsa --vo=null a.wav >mpv.log 2>&1 && echo ok || cat mpv.log'
heard mpv-tone 2 - 440

# the desktop's stack, on the same card
export XDG_RUNTIME_DIR=$D/xdg; mkdir -p "$XDG_RUNTIME_DIR"; chmod 700 "$XDG_RUNTIME_DIR"
pipewire >pw.log 2>&1 & pw=$!
wait_for 20 test -S "$XDG_RUNTIME_DIR/pipewire-0"
wireplumber >wp.log 2>&1 & wp=$!
pipewire-pulse >pp.log 2>&1 & pp=$!
trap 'kill $pp $wp $pw 2>/dev/null' EXIT
is wireplumber ok sh -c 'i=0; until wpctl status 2>/dev/null | grep -q "Built-in Audio Analog Stereo"; do
  i=$((i+1)); [ $i -lt 150 ] || { wpctl status; tail -20 wp.log; exit 1; }; sleep 0.2; done; echo ok'
is sink ok sh -c 'i=0; until pactl list short sinks | grep -q alsa_output; do i=$((i+1)); [ $i -lt 100 ] || { pactl list short sinks; exit 1; }; sleep 0.2; done; echo ok'
is volume ok sh -c 'wpctl set-volume @DEFAULT_AUDIO_SINK@ 1.0 2>wpctl.log && echo ok || cat wpctl.log'
mark; is pw-play '' timeout 30 pw-play a.wav; heard pw-tone 2 12000 440
mark; is paplay '' timeout 30 paplay a.wav; heard pa-tone 2 12000 440
is pw-record ok sh -c 'timeout -s INT 2 pw-record --rate 48000 --channels 2 --format s16 prec.wav >prec.log 2>&1; [ $(stat -c %s prec.wav) -gt 96000 ] && echo ok || cat prec.log'
finish
