#!/usr/bin/env python3
"""Decode passive RMT records under explicit UART hypotheses; never infer a reply."""
import argparse
from bisect import bisect_right
import json
import sys


def decode(symbols, resolution_hz=2_000_000, baud=57600, parity='even'):
    if parity not in ('even', 'none') or not 1000 <= baud <= 1_000_000:
        raise ValueError('unsupported UART hypothesis')
    if not 0 < resolution_hz <= 80_000_000 or not 0 < len(symbols) <= 192:
        raise ValueError('invalid bounded RMT record')
    levels, starts, ends = [], [], []
    at = 0
    for word in symbols:
        if len(word) != 4:
            raise ValueError('RMT word must contain two level/duration pairs')
        for level, duration in (word[:2], word[2:]):
            if level not in (0, 1) or not isinstance(duration, int) or not 0 <= duration <= 32767:
                raise ValueError('invalid RMT level/duration')
            if not duration:
                continue
            if levels and level == levels[-1]:
                ends[-1] += duration
            else:
                starts.append(at)
                ends.append(at + duration)
                levels.append(level)
            at += duration
    if not levels:
        raise ValueError('empty RMT waveform')

    def sample(tick):
        index = bisect_right(starts, tick) - 1
        return levels[index] if index >= 0 and tick < ends[index] else None

    bit = resolution_hz / baud
    accepted = bytearray()
    rejected, truncated, cursor = 0, 0, 0.0
    extra = int(parity == 'even')
    for start, level in zip(starts, levels):
        # Integer RMT timestamps can put a back-to-back start one tick before
        # the calculated boundary; this is quantization, not an extra UART bit.
        if level or start + 1 < cursor:
            continue
        samples = [sample(start + (i + 0.5) * bit) for i in range(10 + extra)]
        if None in samples:
            truncated += 1
            break
        cursor = start + (10 + extra) * bit
        byte = sum(samples[i + 1] << i for i in range(8))
        valid = samples[0] == 0 and samples[-1] == 1
        if extra:
            valid = valid and samples[9] == (byte.bit_count() & 1)
        if valid:
            accepted.append(byte)
        else:
            rejected += 1
    return dict(baud=baud, format='8E1' if extra else '8N1', hex=accepted.hex(),
                accepted_bytes=len(accepted), rejected_frames=rejected,
                tail_truncated=truncated, initial_low=levels[0] == 0,
                protocol_verified=False)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('log')
    args = parser.parse_args()
    incomplete = []
    with open(args.log) as stream:
        for number, line in enumerate(stream, 1):
            marker = 'HCP_CAPTURE '
            if marker not in line:
                continue
            try:
                record = json.loads(line.split(marker, 1)[1])
            except ValueError:
                # USB observation can begin in a partially buffered console
                # line. Retain its location explicitly, then analyze only
                # complete records; never fabricate the missing characters.
                incomplete.append(number)
                continue
            if record.get('event') != 'rmt':
                continue
            results = [decode(record['symbols'], baud=baud, parity=parity)
                       for baud, parity in ((57600, 'even'), (19200, 'none'),
                                            (9600, 'none'), (115200, 'none'))]
            print(json.dumps(dict(index=record['index'], capacity_reached=record['capacity_reached'],
                                  interpretation='candidate UART decoding only', candidates=results)))
    if incomplete:
        print(json.dumps(dict(incomplete_console_line_numbers=incomplete,
                              missing_bytes_reconstructed=False)), file=sys.stderr)


if __name__ == '__main__':
    main()
