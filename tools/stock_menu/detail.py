"""S1MB v4 daylight artwork. Encode on the computer, unpack in short bands."""
import struct
import zlib
from PIL import Image, ImageOps

PANEL = (1024, 682)
SIZE = (1024, 512)
MAX_ROW = 3136

def _dist(p, q):
    return (p[0]-q[0])**2 + (p[1]-q[1])**2 + (p[2]-q[2])**2

def _color(points):
    n = len(points)
    return tuple((sum(channel)+n//2)//n for channel in zip(*points))

def _indices(ids, bits):
    return sum(v << (i*bits) for i,v in enumerate(ids)).to_bytes(bits*2, "little")

def _line(points, a, b, bits):
    levels = (1 << bits)-1
    vec = tuple(y-x for x,y in zip(a,b))
    length = sum(x*x for x in vec)
    palette = [tuple(((levels-j)*x+j*y+levels//2)//levels for x,y in zip(a,b))
               for j in range(levels+1)]
    ids = []
    error = 0
    for p in points:
        t = ((p[0]-a[0])*vec[0]+(p[1]-a[1])*vec[1]+(p[2]-a[2])*vec[2])
        j = min(levels, max(0, (t*levels+length//2)//length))
        error += _dist(p,palette[j])
        ids.append(j)
    return error, bytes(a+b)+_indices(ids,bits)

def _cluster(points, a, b):
    # Seed independent colours on edges, refine off-camera only.
    colors = [a,b]
    for _ in range(2):
        colors.append(max(points,key=lambda p:min(_dist(p,c) for c in colors)))
    for _ in range(2):
        groups = [[],[],[],[]]
        for p in points:
            k = min(range(4),key=lambda i:_dist(p,colors[i]))
            groups[k].append(p)
        colors = [_color(group) if group else c for c,group in zip(colors,groups)]
    ids = [min(range(4),key=lambda i:_dist(p,colors[i])) for p in points]
    error = sum(_dist(p,colors[i]) for p,i in zip(points,ids))
    return error, b"".join(map(bytes,colors))+_indices(ids,2)

def _block(points):
    mean = _color(points)
    a = max(points,key=lambda p:_dist(p,mean))
    if _dist(a,mean)<=4:
        return (0, bytes(mean)), None
    b = max(points,key=lambda p:_dist(p,a))
    a = max(points,key=lambda p:_dist(p,b))
    e,base = _line(points,a,b,2)
    if e<=32:
        return (1,base),None
    ee,extension = _line(points,a,b,3)
    kind = 2
    if ee>64:
        cost,pal = _cluster(points,a,b)
        if cost+32<ee:
            ee,extension,kind = cost,pal,3
    if ee+16>=e:
        return (1,base),None
    return (1,base),((e-ee)/(len(extension)-len(base)),kind,extension)

def _texture_rows(panel):
    """Fit a full-aspect panel crop to the vertical bilinear sampler.

    At each of the 682 LCD pixel centres only two neighbouring texture rows
    contribute. The normal matrix for the least-squares fit is tridiagonal.
    Factor it once, sharing the same solve over all RGB columns. This runs
    on the computer. The camera receives 512 ready-to-upload rows.
    """
    from array import array

    n = SIZE[1]
    stride = SIZE[0]*3
    rgb = panel.tobytes()
    data = array("d", [0]) * (stride*n)
    diag = [0.] * n
    upper = [0.] * n
    for y in range(panel.height):
        v = min(n-1., max(0., (y+.5)*n/panel.height-.5))
        lo = int(v)
        hi = min(n-1, lo+1)
        b = v-lo
        a = 1.-b
        diag[lo] += a*a
        diag[hi] += b*b
        upper[lo] += a*b
        p, q = lo*stride, hi*stride
        for k, value in enumerate(rgb[y*stride:(y+1)*stride]):
            data[p+k] += value*a
            data[q+k] += value*b
    for y in range(1,n):
        scale = upper[y-1]/diag[y-1]
        diag[y] -= scale*upper[y-1]
        for j in range(y*stride,(y+1)*stride):
            data[j] -= data[j-stride]*scale
    raw = bytearray(len(data))
    for y in reversed(range(n)):
        c, d = upper[y], diag[y]
        for j in range(y*stride,(y+1)*stride):
            v = (data[j] - (c*data[j+stride] if c else 0))/d
            data[j] = v
            raw[j] = 0 if v<0 else 255 if v>255 else int(v+.5)
    return Image.frombytes("RGB", SIZE, bytes(raw))


def pack_detail(image):
    panel = ImageOps.fit(image, PANEL, method=Image.Resampling.LANCZOS)
    rgb = ImageOps.flip(_texture_rows(panel))
    pix = rgb.load()
    raw = bytearray()
    for y in range(0,SIZE[1],4):
        choices,upgrades = [],[]
        for x in range(0,1024,4):
            pts = [pix[x+i,y+j] for j in range(4) for i in range(4)]
            base,extra = _block(pts)
            choices.append(base)
            if extra:
                upgrades.append((extra[0],x//4,extra[1],extra[2]))
        # A hard row cap bounds every memory request, even for random noise.
        budget = MAX_ROW-64-sum(len(block) for _,block in choices)
        for gain,i,kind,block in sorted(upgrades,key=lambda x:-x[0]):
            cost = len(block)-len(choices[i][1])
            if cost<=budget:
                choices[i] = kind,block
                budget -= cost
        tags = bytearray(64)
        for i,(kind,_) in enumerate(choices):
            tags[i//4] |= kind << ((i%4)*2)
        raw += tags
        for _,block in choices:
            raw += block
    return struct.pack("<4sBBHHHI",b"S1MB",4,2,*SIZE,0,zlib.crc32(raw))+raw
