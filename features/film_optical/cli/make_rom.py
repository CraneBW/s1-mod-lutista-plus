"""Generate the bounded, integer reference film pack inputs. No third-party data.

The stock numbers/characteristic curves come from our classic look. The
spectral shapes, coupler mix, timing exponents and scan are creative models,
not measurements. Run with --check to audit the checked-in C initializer.
"""
import math
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parent
WAVES = range(400, 701, 10)
KELVIN = [2500, 3200, 4000, 5000, 5500, 6500, 8000, 10000]
TIMES = [0.25, 1, 4, 15, 30, 60, 240]

# R/G/B peak and bandwidth (nm); p in t_eff/t = (t/0.25)^(p-1).
# Stock order is the public FoStock enum.
PEAKS = [
    ((615, 28), (545, 23), (451, 24)),
    ((621, 29), (548, 25), (454, 25)),
    ((623, 30), (547, 25), (456, 24)),
    ((619, 21), (546, 18), (449, 19)),
    ((606, 39), (541, 33), (457, 32)),
    ((620, 23), (545, 21), (450, 21)),
    ((610, 35), (545, 32), (450, 34)),
]
EXPONENTS = [
    (.930, .913, .892), (.937, .908, .880), (.942, .898, .852),
    (.875, .905, .867), (.805,) * 3, (.936, .924, .901), (.780,) * 3
]


def profile_rows():
    text = (ROOT / "film_reference.c").read_text().split("fo_profiles[FO_STOCKS] = {")[1]
    records = re.split(r"\[FO_\w+\] = \{", text.split("\n};")[0])[1:]
    rows = [list(map(int, re.findall(r"-?\d+", row))) for row in records]
    assert len(rows) == 7 and all(len(row) == 38 for row in rows)
    return rows


def bell(x, center, width):
    return math.exp(-0.5 * ((x - center) / width) ** 2)


def partition(values):
    scaled = [round(x * 16384 / sum(values)) for x in values]
    scaled[values.index(max(values))] += 16384 - sum(scaled)
    return scaled


def illuminant(w, temp):
    # Planckian ratio normalized to a green reference (arbitrary units).
    return (550 / w) ** 5 * math.expm1(14387769 / (550 * temp)) / math.expm1(14387769 / (w * temp))


def density(curve, x):
    toe, knee, shoulder, limit, _ = curve
    area = (limit + shoulder - knee - toe) / 2
    if x < knee:
        return max(0, x - toe) ** 2 / (2 * (knee - toe) * area)
    if x > shoulder:
        return 1 - max(0, limit - x) ** 2 / (2 * (limit - shoulder) * area)
    return (x - (toe + knee) / 2) / area


def scan(curve, d):
    toe, knee, shoulder, limit, gamma = curve
    white = (limit + shoulder - knee - toe) * 0.5 * gamma / 4096 ** 2
    x = (2 ** (white * d) - 1) / (2 ** white - 1)
    return x * 12.92 if x <= .0031308 else 1.055 * x ** (1 / 2.4) - .055


def grain_envelope(curve, y):
    """Invert the green print characteristic: density activity times sqrt(local slope)."""
    toe, knee, shoulder, limit, gamma = curve
    area = (limit + shoulder - knee - toe) * .5
    white = area * gamma / 4096**2
    code = min(y/255, 1.)
    light = code/12.92 if code <= .04045 else ((code+.055)/1.055)**2.4
    d = min(1., math.log2(1 + light*(2**white-1)) / white)
    slope = min(1., math.sqrt(2*d*area/(knee-toe)),
                math.sqrt(2*(1-d)*area/(limit-shoulder)))
    return round(255 * (4*d*(1-d))**1.5 * math.sqrt(slope))


def generate():
    profiles = profile_rows()
    basis = [partition([bell(w, c, s) for c, s in [(625, 32), (542, 28), (445, 34)]])
             for w in WAVES]
    # CMY optical-density lobes, including small unwanted absorption tails.
    dyes = [[round(16384 * (.98 * bell(w, c, s) + .02 * bell(w, c, 105))) for w in WAVES]
            for c, s in [(640, 43), (545, 36), (442, 39)]]
    sensitivity, folded, coupling, dlog, print_lut, reciprocity = [], [], [], [], [], []
    for stock, row in enumerate(profiles):
        curves = [row[15 + 5*i:20 + 5*i] for i in range(3)]
        dlog.append([[round(4096 * density(c, -7*4096 + 512*k)) for k in range(65)] for c in curves])
        print_lut.append([[round(65280 * scan(c, k / 128)) for k in range(129)] for c in curves])
        reciprocity.append([[round(65536 * (t / .25) ** (p - 1)) for p in EXPONENTS[stock]]
                            for t in TIMES])
        lobes = [partition([bell(w, *peak) for w in WAVES]) for peak in PEAKS[stock]]
        sensed = [partition([sum(row[3*i + j] * lobes[j][k] for j in range(3))
                             for k in range(31)]) for i in range(3)]
        sensitivity.append(sensed)
        # Exact linear factorization of sum_b S_ib E_b sum_j B_bj RGB_j.
        projections = []
        for temp in KELVIN:
            ratio = [illuminant(w, temp) / illuminant(w, row[-1]) for w in WAVES]
            matrix = [[round(sum(basis[k][j] * s[k] * ratio[k] for k in range(31)) / 32768)
                       for j in range(3)] for s in sensed]
            assert max(map(sum, matrix)) < 65536
            projections.append(matrix)
        folded.append(projections)
        # First-order print cross-absorption minus interlayer inhibition.
        # Store the residual wrt identity, so a row sums to exactly zero.
        matrix = []
        for i in range(3):
            overlap = [sum(x*y for x, y in zip(sensed[i], d)) for d in dyes]
            m = [0, 0, 0]
            if stock not in (4, 6):
                for j in (1, 2):
                    k = (i+j) % 3
                    m[k] = round(144 * overlap[k] / overlap[i]) - row[9+2*i+j-1]
                m[i] = -sum(m)
            matrix.append(m)
        coupling.append(matrix)
    linear = [round(32768 * (x / 12.92 if x <= .04045 else ((x + .055) / 1.055) ** 2.4))
              for x in (k / 255 for k in range(256))]
    envelope = [[grain_envelope(row[20:25], i*4) for i in range(65)] for row in profiles]
    kernel = [[max(0, n - k) for k in range(16)] for n in (4, 8, 16)]
    encode = [round(65280 * (12.92*x if x <= .0031308 else 1.055*x**(1/2.4) - .055))
              for x in (i / 512 for i in range(513))]
    gaussian = [round(16384 * math.exp(-.5 * (i / 64)**2)) for i in range(193)]
    cubic = []
    for i in range(64):
        t = i / 64
        weights = [(1-t)**3, 4 - 6*t*t + 3*t**3, 1 + 3*t + 3*t*t - 3*t**3, t**3]
        cubic.append(partition(weights))
    tables = [
        ("uint16_t", "fo_basis", basis), ("uint16_t", "fo_sense", sensitivity),
        ("uint16_t", "fo_dyes", dyes), ("uint16_t", "fo_temperatures", KELVIN),
        ("uint16_t", "fo_folded", folded), ("int16_t", "fo_coupling", coupling),
        ("uint32_t", "fo_times_ms", [int(t*1000) for t in TIMES]),
        ("uint32_t", "fo_reciprocity_q16", reciprocity),
        ("uint16_t", "fo_linear", linear),
        ("uint16_t", "fo_log2", [round(4096 * math.log2(1 + i/256)) for i in range(257)]),
        ("uint16_t", "fo_dlog", dlog), ("uint16_t", "fo_print", print_lut),
        ("uint8_t", "fo_kernel", kernel), ("uint8_t", "fo_envelope", envelope),
        ("uint16_t", "fo_encode", encode), ("uint16_t", "fo_gaussian", gaussian),
        ("uint16_t", "fo_cubic", cubic)
    ]
    result = ["/* Generated by make_rom.py. Parametric model; not measured data. */"]
    total = 0
    for typ, name, table in tables:
        dims, data, count = "", table, 1
        while isinstance(data, list):
            dims += f"[{len(data)}]"
            count *= len(data)
            data = data[0]
        size = count * int(re.search(r"\d+", typ)[0]) // 8
        total += size
        prefix = "static "
        result.append(f"{prefix}const {typ} {name}{dims} = {initializer(table)}; /* {size} B */")
    return "\n".join(result) + f"\n/* Offline table payload: {total} B (excluding alignment). */\n"


def initializer(values, depth=0):
    if isinstance(values[0], list):
        parts = [initializer(v, depth + 1) for v in values]
    elif len(values) < 17:
        return "{" + ", ".join(map(str, values)) + "}"
    else:
        parts = [", ".join(map(str, values[i:i+12])) for i in range(0, len(values), 12)]
    return "{\n" + ",\n".join("    " * (depth+1) + s for s in parts) + "\n" + "    " * depth + "}"


if __name__ == "__main__":
    output = ROOT / "film_rom.inc"
    table = generate()
    if sys.argv[1:] == ["--check"]:
        if output.read_text() != table:
            sys.exit("ROM differs; regenerate and review FO_MODEL_REV")
    else:
        output.write_text(table)
    print(table.splitlines()[-1])
