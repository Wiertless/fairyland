# Screenshot checks for phosh.sh (PNG as lxkrun writes it: 8-bit RGB, one IDAT, rows filtered "Up").
#   png.py flat IMG x0 y0 x1 y1        % of the region (fractions) that is not its most common colour
#   png.py diff A B x0 y0 x1 y1        % of the region that differs between two shots
#   png.py color IMG RRGGBB            % of the shot within 8 levels of the colour
import collections, struct, sys, zlib

def load(path):
    d = open(path, 'rb').read()
    w, h = struct.unpack('>II', d[16:24])
    i, z = 8, b''
    while i < len(d):
        n = struct.unpack('>I', d[i:i + 4])[0]
        if d[i + 4:i + 8] == b'IDAT':
            z += d[i + 8:i + 8 + n]
        i += 12 + n
    raw, prev, rows, s = zlib.decompress(z), bytes(w * 3), [], w * 3 + 1
    for y in range(h):
        assert raw[y * s] == 2
        line = raw[y * s + 1:(y + 1) * s]
        if line.count(0) != len(line):
            prev = bytes((a + b) & 255 for a, b in zip(prev, line))
        rows.append(prev)
    return w, h, rows

def region(img, box):
    w, h, rows = img
    x0, y0, x1, y1 = (float(v) for v in box)
    for y in range(int(y0 * h), int(y1 * h)):
        r = rows[y]
        for x in range(int(x0 * w), int(x1 * w)):
            yield r[x * 3:x * 3 + 3]

mode = sys.argv[1]
if mode == 'flat':
    c = collections.Counter(region(load(sys.argv[2]), sys.argv[3:7]))
    n = sum(c.values())
    print('%.2f' % (100 * (n - c.most_common(1)[0][1]) / n))
elif mode == 'diff':
    a, b = (list(region(load(p), sys.argv[4:8])) for p in sys.argv[2:4])
    print('%.2f' % (100 * sum(x != y for x, y in zip(a, b)) / max(len(a), 1)))
elif mode == 'color':
    want = bytes.fromhex(sys.argv[3])
    c = collections.Counter(region(load(sys.argv[2]), (0, 0, 1, 1)))
    print('%.2f' % (100 * sum(n for px, n in c.items() if all(abs(a - b) <= 8 for a, b in zip(px, want))) / sum(c.values())))
