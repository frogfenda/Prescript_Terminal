"""Authoring only: trace the clean reference into editable SVG, then close the fingertip.

Usage: python scripts/fit_boot_emblem.py <output-directory>
No raster images are embedded in the SVG. This does not rebuild firmware assets.
"""
import argparse
import math
from pathlib import Path
import struct
import zlib


def read_png(path):
    blob = path.read_bytes()
    offset, compressed = 8, bytearray()
    while offset < len(blob):
        size = struct.unpack_from('>I', blob, offset)[0]
        kind, data = blob[offset + 4:offset + 8], blob[offset + 8:offset + 8 + size]
        offset += size + 12
        if kind == b'IHDR':
            width, height, depth, color, _, _, interlace = struct.unpack('>IIBBBBB', data)
        elif kind == b'IDAT':
            compressed.extend(data)
    if depth != 8 or color not in (2, 6) or interlace:
        raise ValueError('Expected noninterlaced 8-bit RGB/RGBA PNG')
    channels = 3 if color == 2 else 4
    stride, raw = width * channels, zlib.decompress(compressed)
    rows, previous, offset = [], bytearray(stride), 0
    for _ in range(height):
        mode = raw[offset]
        row = bytearray(raw[offset + 1:offset + 1 + stride])
        offset += stride + 1
        for x in range(stride):
            left = row[x - channels] if x >= channels else 0
            above = previous[x]
            corner = previous[x - channels] if x >= channels else 0
            if mode == 0:
                prediction = 0
            elif mode == 1:
                prediction = left
            elif mode == 2:
                prediction = above
            elif mode == 3:
                prediction = (left + above) // 2
            elif mode == 4:
                p = left + above - corner
                distances = [abs(p - value) for value in (left, above, corner)]
                prediction = (left, above, corner)[distances.index(min(distances))]
            else:
                raise ValueError('Unknown PNG filter')
            row[x] = (row[x] + prediction) & 255
        rows.append(row)
        previous = row
    return width, height, channels, rows


def components(mask):
    remaining, found = set(mask), []
    while remaining:
        seed = remaining.pop()
        stack, group = [seed], {seed}
        while stack:
            x, y = stack.pop()
            for point in ((x - 1, y), (x + 1, y), (x, y - 1), (x, y + 1)):
                if point in remaining:
                    remaining.remove(point)
                    group.add(point)
                    stack.append(point)
        if len(group) >= 24:
            found.append(group)
    return sorted(found, key=len, reverse=True)


def bounds(points):
    return (min(p[0] for p in points), min(p[1] for p in points),
            max(p[0] for p in points), max(p[1] for p in points))


def simplify(points, tolerance=1.1):
    if len(points) <= 2:
        return points
    a, b = points[0], points[-1]
    dx, dy = b[0] - a[0], b[1] - a[1]
    distance = math.hypot(dx, dy)
    deviations = [abs(dy * (p[0] - a[0]) - dx * (p[1] - a[1])) / distance
                  if distance else math.dist(a, p) for p in points]
    maximum = max(deviations)
    if maximum <= tolerance:
        return [a, b]
    index = deviations.index(maximum)
    return simplify(points[:index + 1], tolerance)[:-1] + simplify(points[index:], tolerance)


def outlines(mask):
    edges = {}
    for x, y in mask:
        for neighbor, start, end in (
            ((x, y - 1), (x, y), (x + 1, y)),
            ((x + 1, y), (x + 1, y), (x + 1, y + 1)),
            ((x, y + 1), (x + 1, y + 1), (x, y + 1)),
            ((x - 1, y), (x, y + 1), (x, y))):
            if neighbor not in mask:
                edges.setdefault(start, []).append(end)
    loops = []
    while edges:
        start = min(edges)
        current, loop = start, [start]
        while True:
            choices = edges[current]
            if len(choices) > 1 and len(loop) > 1:
                # Keep diagonally touching regions separate at a shared vertex.
                dx, dy = current[0] - loop[-2][0], current[1] - loop[-2][1]
                end = max(choices, key=lambda p: dx * (p[1] - current[1]) - dy * (p[0] - current[0]))
                choices.remove(end)
            else:
                end = choices.pop()
            if not choices:
                del edges[current]
            current = end
            loop.append(current)
            if current == start:
                break
        area = sum(a[0] * b[1] - b[0] * a[1] for a, b in zip(loop, loop[1:])) / 2
        if abs(area) < 12:
            continue
        # Suppress raster edge stair steps before fitting, without sampling color noise.
        ring = loop[:-1]
        weights = [1, 2, 3, 4, 5, 6, 5, 4, 3, 2, 1]
        loop = [tuple(sum(ring[(i + j - 5) % len(ring)][axis] * weight
                          for j, weight in enumerate(weights)) / 36 for axis in (0, 1))
                for i in range(len(ring))]
        loop.append(loop[0])
        start = loop[0]
        # Split a closed contour at opposite points before simplifying.
        opposite = max(range(len(loop) - 1), key=lambda n: math.dist(start, loop[n]))
        reduced = simplify(loop[:opposite + 1])[:-1] + simplify(loop[opposite:])[:-1]
        loops.append(reduced)
    return loops


def contour_path(mask):
    paths = []
    for loop in outlines(mask):
        # Smooth shallow turns, retain corners in the finger folds and petal tips.
        tangents = []
        for i, point in enumerate(loop):
            before, after = loop[i - 1], loop[(i + 1) % len(loop)]
            incoming = (point[0] - before[0], point[1] - before[1])
            outgoing = (after[0] - point[0], after[1] - point[1])
            denominator = math.hypot(*incoming) * math.hypot(*outgoing)
            cosine = sum(a * b for a, b in zip(incoming, outgoing)) / denominator if denominator else 0
            tangent = (after[0] - before[0], after[1] - before[1])
            length = math.hypot(*tangent)
            tangents.append((tangent[0] / length, tangent[1] / length) if cosine > 0.40 and length else (0, 0))
        commands = [f'M{loop[0][0]:.2f} {loop[0][1]:.2f}']
        for i, point in enumerate(loop):
            j = (i + 1) % len(loop)
            end, distance = loop[j], math.dist(point, loop[j]) / 3
            t1, t2 = tangents[i], tangents[j]
            commands.append(f'C{point[0] + t1[0] * distance:.2f} {point[1] + t1[1] * distance:.2f} '
                            f'{end[0] - t2[0] * distance:.2f} {end[1] - t2[1] * distance:.2f} '
                            f'{end[0]:.2f} {end[1]:.2f}')
        paths.append(' '.join(commands) + ' Z')
    return ' '.join(paths)


def circular_moon(mask):
    # Two tapered bands. Every long edge is a true circle (SVG A, rx == ry).
    # Their common endpoints are measured from the clean reference.
    cx, top = 1086.0, 204.0
    samples = [[], [], [], []]
    for y in range(290, 541, 3):
        xs = sorted(x for x, py in mask if py == y)
        runs = []
        for x in xs:
            if runs and x <= runs[-1][-1] + 4:
                runs[-1].append(x)
            else:
                runs.append([x])
        if len(runs) != 4:
            continue
        edges = ((runs[0][0], runs[3][-1]), (runs[0][-1], runs[3][0]),
                 (runs[1][0], runs[2][-1]), (runs[1][-1], runs[2][0]))
        for points, pair in zip(samples, edges):
            points.extend((x, y) for x in pair)
    circles = []
    for points, half_width in zip(samples, (110.0, 106.0, 110.0, 106.0)):
        def error(cy):
            radius = math.hypot(half_width, cy - top)
            return sum((math.hypot(x - cx, y - cy) - radius) ** 2 for x, y in points)
        low, high = 320.0, 460.0
        for _ in range(80):
            a, b = (2 * low + high) / 3, (low + 2 * high) / 3
            if error(a) < error(b):
                high = b
            else:
                low = a
        cy = (low + high) / 2
        radius = math.hypot(half_width, cy - top)
        rms = math.sqrt(error(cy) / len(points))
        circles.append((cy, radius, half_width))
        print(f'Circle center=({cx:.2f},{cy:.2f}) radius={radius:.2f} edge RMS={rms:.2f}px')
    result = []
    for name, outer, inner in [('outer', circles[0], circles[1]), ('inner', circles[2], circles[3])]:
        ro, ri, ho, hi = outer[1], inner[1], outer[2], inner[2]
        path = (f'M{cx-ho:.2f} {top:.2f} '
                f'A{ro:.3f} {ro:.3f} 0 1 0 {cx+ho:.2f} {top:.2f} '
                f'L{cx+hi:.2f} {top:.2f} '
                f'A{ri:.3f} {ri:.3f} 0 1 1 {cx-hi:.2f} {top:.2f} Z')
        result.append(f'<path id="moon-{name}" fill="#fffae6" d="{path}"/>')
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    width, height, channels, rows = read_png(root / 'assets/boot/reference/emblem-deblurred.png')
    gold, blue = set(), set()
    for y, row in enumerate(rows):
        for x in range(width):
            r, g, b = row[x * channels:x * channels + 3]
            if r > 145 and g > 130 and b < r * .93:
                gold.add((x, y))
            elif b > 100 and b > r * 1.15:
                blue.add((x, y))
    gold_groups, blue_groups = components(gold), components(blue)
    print('Gold:', [(len(p), bounds(p)) for p in gold_groups])
    print('Blue:', [(len(p), bounds(p)) for p in blue_groups])
    args.output.mkdir(parents=True, exist_ok=True)
    paths = circular_moon(gold_groups[0])
    for group in gold_groups[1:]:
        paths.append(f'<path id="hand-outline" fill="#eedebc" fill-rule="evenodd" d="{contour_path(group)}"/>')
    top = next(p for p in blue_groups if bounds(p)[3] < 125)
    sides = sorted((p for p in blue_groups if p is not top), key=lambda p: bounds(p)[0])
    petals = [top, {p for p in sides[0] if p[1] <= 160}, {p for p in sides[1] if p[1] <= 160},
              {p for p in sides[0] if p[1] >= 157}, {p for p in sides[1] if p[1] >= 157}]
    for index, group in enumerate(petals):
        paths.append(f'<path id="petal-{index}" fill="url(#petal-color)" fill-rule="evenodd" d="{contour_path(group)}"/>')
    body = '\n  '.join(paths)
    base = (f'<svg xmlns="http://www.w3.org/2000/svg" width="{width}" height="{height}" '
            f'viewBox="0 0 {width} {height}">\n  '
            '<defs><linearGradient id="petal-color" gradientUnits="userSpaceOnUse" x1="977" y1="31" x2="1200" y2="237">'
            '<stop stop-color="#52afff"/><stop offset="1" stop-color="#51a9f5"/></linearGradient></defs>\n  '
            f'<rect width="{width}" height="{height}" fill="#000"/>\n  '
            + body + '\n{closure}\n</svg>\n')
    closure = '<path id="fingertip-closure" d="M1073 132 L1073 162" fill="none" stroke="#eedebc" stroke-width="6" stroke-linecap="round"/>'
    (args.output / 'emblem-fit-original.svg').write_text(base.replace('{closure}', ''), encoding='utf8')
    (args.output / 'emblem-fit-closed.svg').write_text(base.replace('{closure}', '  ' + closure), encoding='utf8')


if __name__ == '__main__':
    main()
