"""Declared and active resources of fixed_vert_lph_gen/fixed_frag_lph_cpf.

Only disabled resources may use placeholders. ColorSync tables, TRCs, cubes,
YCbCr matrices and filter weights supplied by a caller remain raw input bytes.
"""

# Buffer indices are separate for the vertex and fragment stages. Sizes match
# the native matrices/GammaLUTs/asg77 tables, except color parameters use their
# one-float4 pointer view until an actual color program supplies its bank.
DISABLED_BUFFERS = {
    ('v', 4): (32, False),
    ('f', 3): (48, False),
    ('f', 4): (16, False),
    ('f', 7): (131072, True),
    ('f', 8): (6144, True),
}
TEXTURE_TYPES = {index: 2 if index < 12 else 7 for index in range(3, 15)}


def required_bindings(fragment: bytes, vertex: bytes, uniform: bytes) -> tuple[dict[tuple[str, int], int], set[int]]:
    """Read selectors without inventing resource data or inspecting output pixels."""
    buffers = {}
    textures = set()
    def require(key, length):
        buffers[key] = max(buffers.get(key, 0), length)
    if vertex[0] > 1 or vertex[1] > 1:
        require(('v', 4), 32)
    for image in range(fragment[36]):
        at = image * 16
        if fragment[at + 14] >= 128:
            textures.update(3 + image + plane * 2 for plane in range(fragment[at + 12]))
            if fragment[at + 12] and fragment[at + 2] == 9:
                require(('f', 8), 6144)
        if fragment[at] in (26, 36, 41, 43, 44):
            require(('f', 3), (image + 1) * 24)
        components = fragment[at + 10]
        for stage,opcode in enumerate(fragment[at + 4:at + 10]):
            if opcode in (1, 2, 8, 9, 10, 13, 15, 17, 18, 19, 20, 21) or (components > 0 and opcode in (3, 4, 5, 6, 7, 14, 16)):
                rows = {1:4,2:1,3:3,4:4,5:5,6:7,7:2,8:1,9:1,10:1,13:1,14:1,15:1,16:1,17:2,18:4,19:2,20:4,21:3}[opcode]
                require(('f', 4), (image * 42 + stage * 7 + rows) * 16)
            if opcode == 7 and components > 0:
                textures.add(10 + image)
            if opcode in (8, 9, 10, 19):
                textures.add(12 + image)
            if opcode in (11, 12) and components > 0:
                require(('f', 7), 131072)
            if opcode in (1, 8, 9, 10):
                components = 3
        if fragment[47] & 1 and len(uniform) > 153 and uniform[153] & (1 << image):
            require(('f', 7), 131072)
    if fragment[33] == 60:
        textures.add(4)
    if fragment[33] in (97, 98):
        require(('f', 7), 131072)
    if fragment[33] == 119:
        textures.add(14)
    if fragment[39]:
        textures.add(9)
    return buffers, textures
