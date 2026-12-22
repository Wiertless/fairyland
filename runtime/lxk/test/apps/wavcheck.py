# What was played (lxkrun's WAV files, sound.sh) or recorded.
#   wavcheck.py mark DIR                        -> a mark: everything in DIR so far
#   wavcheck.py check DIR|FILE MARK SECONDS PEAK FREQ...   -> "ok", or what is there instead
# Looks at what came after MARK (0,0: all), silence cut off both ends and out of the middle. SECONDS: how long the
# sound lasts, PEAK: its largest sample (0: silence expected); "-": not checked. One FREQ: the tone's frequency,
# from its zero crossings; several: each must be in the mix.
import array, glob, math, os, sys, wave


def read(path):
    with wave.open(path) as w:
        a = array.array('h', w.readframes(w.getnframes()))
        ch = w.getnchannels()
        return w.getframerate(), [sum(a[i:i + ch]) // ch for i in range(0, len(a), ch)], max(map(abs, a), default=0)


def files(d):
    return sorted(glob.glob(d + '/*.wav')) if os.path.isdir(d) else [d]


if sys.argv[1] == 'mark':
    f = files(sys.argv[2])
    print('%d,%d' % (len(f) - 1, len(read(f[-1])[1])) if f else '0,0')
    sys.exit()

path, mark, seconds, peak, freqs = sys.argv[2], sys.argv[3], sys.argv[4], sys.argv[5], [float(f) for f in sys.argv[6:]]
first, offset = map(int, mark.split(','))
rate, samples, top = 0, [], 0
for i, f in enumerate(files(path)):
    if i < first:
        continue
    r, s, p = read(f)
    if i == first:
        s = s[offset:]
    if not any(s):
        continue
    if rate and r != rate:
        sys.exit('rates %d and %d' % (rate, r))
    rate, top = r, max(top, p)
    samples += s

# cut silence: runs of 64 samples or more near zero
sound, run, gaps = [], [], 0
for v in samples:
    if abs(v) < 8:
        run.append(v)
        continue
    if len(run) < 64:
        sound += run
    elif sound:
        gaps += 1
    run = []
    sound.append(v)

if peak == '0':
    sys.exit(print('ok') if not sound else 'not silent: %.2f s, peak %d' % (len(sound) / rate, top))
if not sound:
    sys.exit('silent')
dur = len(sound) / rate
what = '%.2f s, peak %d, %d gaps' % (dur, top, gaps)
bad = []
if seconds != '-' and not float(seconds) - 0.2 <= dur <= float(seconds) + 0.3:
    bad.append('length')
if peak != '-' and not 0.85 * float(peak) <= top <= 1.15 * float(peak):
    bad.append('peak')
if len(freqs) == 1:
    ups = sum(1 for a, b in zip(sound, sound[1:]) if a < 0 <= b)
    got = ups / dur
    what += ', %.1f Hz' % got
    if abs(got - freqs[0]) > freqs[0] * 0.02:
        bad.append('frequency')
else:
    for f in freqs:  # averaged over 50 ms pieces: resamplers are a per mille off the pitch
        n = rate // 20
        amps = []
        for at in range(0, len(sound) - n + 1, n):
            re = sum(v * math.cos(2 * math.pi * f * i / rate) for i, v in enumerate(sound[at:at + n]))
            im = sum(v * math.sin(2 * math.pi * f * i / rate) for i, v in enumerate(sound[at:at + n]))
            amps.append(2 * math.hypot(re, im) / n)
        amp = sum(amps) / max(len(amps), 1)
        what += ', %g Hz at %d' % (f, amp)
        if amp < 3000:
            bad.append('no %g Hz' % f)
print('ok' if not bad else 'wrong %s: %s' % (' '.join(bad), what))
