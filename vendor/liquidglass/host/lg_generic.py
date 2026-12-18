"""Source-derived runtime config and ABI validation for the generic port.

This inventory is an integration gate, not permission to drop a required draw.
The caller must retain/report an unmet branch if its configuration is outside it.
All 49 meaningful bytes retain Apple's layout; trailing pool padding is ignored.
"""

import json
from pathlib import Path

_TABLES = json.loads(Path(__file__).with_name('lg_generic_tables.json').read_text(encoding='utf-8'))

# Native fixed_frag_lph_cpf explicitly handles these selector ranges, including
# native NaN-result sentinels. get_config's producer tables end at120/47.
TEXTURE_FUNCTIONS = frozenset(range(122))
IMAGE_FUNCTIONS = frozenset(range(49))
BLENDS = frozenset(range(64))


def unsupported(data: bytes, attachments: int) -> list[str]:
    if len(data) < 49:
        return ["fragment configuration is shorter than 49 bytes"]
    b = data
    issues = []
    if attachments not in (1, 2, 3):
        issues.append(f"attachment count {attachments}")
    if b[32] not in (0, 1, 2):
        issues.append(f"vertex layout {b[32]}")
    if b[33] not in TEXTURE_FUNCTIONS:
        issues.append(f"texture function {b[33]}")
    if b[34] not in BLENDS:
        issues.append(f"blend {b[34]}")
    if b[35] not in (0, 1, 2, 3, 4):
        issues.append(f"destination function {b[35]}")
    if b[36] > 2:
        issues.append(f"image count {b[36]}")
    if b[37] >= attachments or b[38] > 1:
        issues.append("destination index/count")
    for image in range(min(b[36], 2)):
        o = image * 16
        if b[o] not in IMAGE_FUNCTIONS:
            issues.append(f"image{image} function {b[o]}")
        if b[o + 1] > 7 or b[o + 2] > 15:
            issues.append(f"image{image} coordinates/filter outside packed spec")
        if any(b[o + 4:o + 10]) and b[o + 10] > 4:
            issues.append(f"image{image} colour input count exceeds float4")
        if b[o + 12] > 3 or b[o + 13] > 2:
            issues.append(f"image{image} plane/coordinate count outside source tables")
        if b[o + 14] < 128 and b[o + 14] >= attachments:
            issues.append(f"image{image} missing attachment")
    return issues


def validate_generic_config(fragment: bytes, attachments: int, vertex: bytes | None = None) -> None:
    """Reject configurations outside the extracted byte/resource ABI."""
    issues = unsupported(fragment, attachments)
    if vertex is not None:
        if len(vertex) < 4:
            issues.append("vertex configuration is shorter than 4 bytes")
        else:
            if vertex[2] not in (0, 1, 2):
                issues.append(f"vertex layout {vertex[2]}")
            if vertex[0] > 2 or vertex[1] > 2:
                issues.append("vertex texture-coordinate count outside source tables")
    if issues:
        raise ValueError("unsupported generic draw: " + "; ".join(issues))


def build_config_from_spec(spec: bytes) -> bytes:
    """Transcribe get_config@18a64c430 from its19-byte packed fragment spec.

    Texture enums0..120 and image enums0..47 are bounded by the source tables;
    the enum sentinels are not permission to read beyond those tables.
    All49meaningful output bytes are specified; source zeros all52bytes first.
    """
    if len(spec) < 19:
        raise ValueError('fragment spec is shorter than19bytes')
    control=int.from_bytes(spec[14:18],'little');flags=spec[18]
    texture=control&127
    if texture>=len(_TABLES['texture_flags']):
        raise ValueError('texture function has no source table entry')
    count=_TABLES['texture_image_count'][texture]
    out=bytearray(52);out[14]=out[30]=255
    blend=(control>>8)&63
    out[32:49]=bytes(((control>>19)&3,texture,blend,(control>>16)&7,count,
                      (control>>24)&3,0,(control>>22)&32,_TABLES['format_lum_clip'][texture],
                      (flags>>5)&1,(control>>31)&1,flags&1,(flags>>6)&1,
                      (flags>>1)&1,(flags>>3)&1,(flags>>2)&1,0))
    needs_dest=blend!=62 or bool(_TABLES['texture_flags'][texture]&2)
    for i in range(count):
        source=i*7;target=i*16
        image=int.from_bytes(spec[source:source+2],'little');a=spec[source+2]
        colors=int.from_bytes(spec[source+3:source+7],'little')
        function=image&63
        if function>=len(_TABLES['image_flags']):
            raise ValueError('image function has no source table entry')
        out[target:target+3]=bytes((function,(image>>6)&7,(image>>9)&15))
        out[target+4:target+10]=bytes((a>>3,colors&31,(colors>>5)&31,(colors>>10)&31,
                                          (colors>>15)&31,(colors>>20)&31))
        out[target+10:target+15]=bytes((a&7,(colors>>25)&1,_TABLES['image_plane_count'][function],
                                      _TABLES['image_texcoord_count'][function],
                                      ((image-65536 if image&32768 else image)>>13)&255))
        needs_dest |= bool(_TABLES['image_flags'][function]&8)
    out[38]=int(needs_dest)
    return bytes(out)


def build_config(constants: dict[str,int], *, hardware_blend:int=62) -> bytes:
    """Adapt coherent native function constants to the original packed spec.

    Derived image/plane/coordinate counts come from source tables, and native
    get_config writes LUTbyte48as0. Supplied derived counts are therefore not
    treated as independently configurable fields of the original packed spec.
    """
    fc=constants;texture=fc.get('fc_texture_function',0);blend=fc.get('fc_blend_function',62)
    if hardware_blend!=62:
        if blend!=62:raise ValueError('a spec cannot push a second blend over its shader blend')
        blend=hardware_blend
    if not 0<=texture<len(_TABLES['texture_flags']):raise ValueError('texture function has no source table entry')
    spec=bytearray(19)
    for i in range(_TABLES['texture_image_count'][texture]):
        def value(name,default=0):return fc.get('fc_'+name+str(i),default)
        image=value('image_function')|(value('coord_function')<<6)|(value('filter')<<9)|(((value('memoryless_index')-1)&7)<<13)
        op=list(value('color_opcodes').to_bytes(4,'little'))+list(value('color_opcodes_ext').to_bytes(2,'little'))
        if any(x>31 for x in op):raise ValueError('color opcode exceeds the packed5-bitfield')
        spec[i*7:i*7+2]=image.to_bytes(2,'little')
        spec[i*7+2]=value('color_inputs')|(op[0]<<3)
        colors=sum(op[k]<<(5*(k-1)) for k in range(1,6))|(value('color_opaque')<<25)
        spec[i*7+3:i*7+7]=colors.to_bytes(4,'little')
    control=texture|(blend<<8)|(fc.get('fc_destination_function',0)<<16)|(fc.get('fc_vertex_layout',0)<<19)|(fc.get('fc_dest_index',0)<<24)|(bool(fc.get('fc_noise_width',0))<<27)|(fc.get('fc_extended_range',0)<<31)
    spec[14:18]=control.to_bytes(4,'little')
    spec[18]=fc.get('fc_unbounded_range',0)|(fc.get('fc_has_premultiply',0)<<1)|(fc.get('fc_has_edr_factor',0)<<2)|(fc.get('fc_has_hdr_scale',0)<<3)|(fc.get('fc_clamp_color',0)<<5)|(fc.get('fc_debug_xr',0)<<6)
    return build_config_from_spec(spec)
