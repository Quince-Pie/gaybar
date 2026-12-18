"""Swift String canonical equality on the target's Unicode 17 data.

The packed normalization table is the original 8,192 bytes at libswiftCore
194106000. Its sparse lookup is 193d87b78; norm data is 193d87d34 and CCC is
193fb2880 (normData >> 3). Python 3.14 supplies Unicode 16 decomposition and
composition, exhaustively checked against the target's canonical mappings.
The target adds 34 combining classes, so Python's NFC alone is insufficient.
"""
from pathlib import Path
import struct
import unicodedata

_DATA = Path(__file__).with_name('swift_unicode_norm.bin').read_bytes()


def combining_class(codepoint):
    if not 0 <= codepoint <= 0x10ffff:
        raise ValueError('Unicode codepoint must be in 0..0x10ffff')
    if codepoint < 0xc0:
        return 0
    block = codepoint // 272
    major, minor = divmod(block, 64)
    count = struct.unpack_from('<Q', _DATA, 0x1a0)[0]
    if major >= count:
        return 0
    mask = struct.unpack_from('<Q', _DATA, 0x1a0 + 8 * (major + 1))[0]
    if not (mask >> minor & 1):
        return 0
    rank = struct.unpack_from('<H', _DATA, 0xf50 + major * 2)[0]
    rank += (mask & ((1 << minor) - 1)).bit_count()
    start = 0x1a0 + 8 * (count + 1 + rank * 5)
    word, bit = divmod(codepoint - block * 272, 64)
    mask = struct.unpack_from('<Q', _DATA, start + word * 8)[0]
    if not (mask >> bit & 1):
        return 0
    rank2 = struct.unpack_from('<H', _DATA, 0xf50 + 2 * (count + rank * 5 + word))[0]
    rank2 += (mask & ((1 << bit) - 1)).bit_count()
    index = (struct.unpack_from('<Q', _DATA, start + 32)[0] >> 16) + rank2
    value = struct.unpack_from('<H', _DATA, 0x1ef0 + 2 * _DATA[0x12ba + index])[0]
    return (value >> 3) & 255


def nfc(value):
    # NSGlassEffectView accepts NSString UTF-16. Its Swift String bridge joins
    # valid surrogate pairs and replaces each unpaired code unit with U+FFFD.
    if any(0xd800 <= ord(char) <= 0xdfff for char in value):
        value = value.encode('utf-16-le', 'surrogatepass').decode('utf-16-le', 'replace')
    # Fast path still uses the target table to verify all ordering classes.
    if all(combining_class(ord(c)) == unicodedata.combining(c) for c in value):
        return unicodedata.normalize('NFC', value)
    decomposed = unicodedata.normalize('NFD', value)
    ordered = []
    classes = []
    for char in decomposed:
        current = combining_class(ord(char))
        position = len(ordered)
        while current and position and classes[position - 1] > current:
            position -= 1
        ordered.insert(position, char)
        classes.insert(position, current)
    result = []
    starter = None
    previous_class = 0
    for char, current in zip(ordered, classes, strict=True):
        if starter is not None and (previous_class < current or previous_class == 0):
            composite = unicodedata.normalize('NFC', result[starter] + char)
            if len(composite) == 1:
                result[starter] = composite
                continue
        if current == 0:
            starter = len(result)
        result.append(char)
        previous_class = current
    return ''.join(result)
