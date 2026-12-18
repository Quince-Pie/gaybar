"""Independent frame-plan candidate built only from scene/material inputs and extracted host functions.

No capture parser or Apple intermediate texture is used here. The supplied background is the scene's
already-composited BGRA8 pixels; every glass capture, pyramid, SDF and final draw is produced by this plan.
"""

import copy
import json
from pathlib import Path
import struct
import subprocess
import sys

import numpy as np

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'liquidglass/host'))
import lg_host as H
import lg_tint as T
import lg_colormap as C
import lg_luma as L
import lg_generic as G
import lg_generic_resources as GR

IDENTITY = (1, 1, 0, 0, 1, 1, 0, 0)
VERTEX_ATTRIBUTES = [[0, 31, 0, 1], [1, 29, 16, 1], [2, 29, 24, 1], [3, 27, 32, 1]]


def vertices(positions, tc0=None, tc1=None, color=(1, 1, 1, 1)):
    tc0 = [(0, 0)] * len(positions) if tc0 is None else tc0
    tc1 = [(0, 0)] * len(positions) if tc1 is None else tc1
    return b''.join(struct.pack('<8f4e8x', *p, 0, 1, *a, *b, *color)
                    for p, a, b in zip(positions, tc0, tc1, strict=True))


def rectangle(rect):
    x, y, w, h = rect
    return [(x, y), (x + w, y), (x + w, y + h), (x, y + h)]


def numeric(value):
    if isinstance(value, dict):
        if 'color' in value:
            return tuple(value['color'])
        if 'size' in value:
            return tuple(value['size'])
    return value


def vcm(data):
    if data is None:
        raise NotImplementedError('this draw requires a material colour matrix')
    return H.vibrant_color_matrix_uniforms(data['m'], clamp=data['clamp'] or 0,
                                          preserve_hue=data['preserveHue'] or 0, gamma=2.2)


def uber(image=b'', blend=(), effect=()):
    data = bytearray(256)
    data[:len(image)] = image
    data[96:96 + len(blend) * 2] = struct.pack('<%de' % len(blend), *blend)
    data[144:152] = struct.pack('<4e', 1, 1, 1, 1)
    data[208:208 + len(effect) * 2] = struct.pack('<%de' % len(effect), *effect)
    return bytes(data)


class FramePlan:
    def __init__(self, directory, size, background, *, slangc=None, generic=False):
        self.directory = Path(directory)
        self.directory.mkdir(parents=True, exist_ok=False)
        self.size = tuple(size)
        self.slangc = str(slangc or ROOT / 'work/slang-head/bin/slangc')
        self.spec = {'textures': {}, 'pipelines': {}, 'ours_srcs': {}, 'steps': []}
        self._files = 0
        self._compiled = {}
        self._pipelines = {}
        self.generic = generic
        self._generic_configs = {}
        if len(background) != size[0] * size[1] * 4:
            raise ValueError('background must be tightly packed BGRA8 pixels matching target size')
        self.texture('background', size, data=background)
        self.texture('target', size, data=background)
        self.texture('attachment1', size, fmt=115)
        if self.generic:
            self._prepare_generic_resources()
        self.vertex_library = self.compile('lg_metal_vert.slang', LG_HALF=1)

    def _prepare_generic_resources(self):
        if hasattr(self, '_generic_disabled_buffers'):
            return
        # Bind every declared resource, even when the runtime selector disables
        # its use. Active resources must be supplied to draw(), below.
        self.texture('generic_placeholder', (1,1))
        self.texture('generic_placeholder_cube', (1,1,1), fmt=115)
        self.texture('generic_noise', (32,32), data=(ROOT / 'liquidglass/assets/lg_noise_bgra8.bin').read_bytes())
        self._generic_disabled_buffers = {key: self.file(bytes(length)) for key,(length,_) in GR.DISABLED_BUFFERS.items()}
        self._generic_buffer_files = {}

    def file(self, data):
        name = f'input_{self._files:05d}.bin'
        self._files += 1
        (self.directory / name).write_bytes(data)
        return name

    def texture(self, name, size, *, fmt=80, mips=1, data=None, pixel_size=None):
        if len(size) not in (2, 3):
            raise ValueError('texture size must have two or three dimensions')
        bpp = pixel_size if pixel_size is not None else {80: 4, 115: 8}[fmt]
        if bpp <= 0:
            raise ValueError('pixel size must be positive')
        depth = size[2] if len(size) == 3 else 1
        count = sum(max(1, size[0] >> level) * max(1, size[1] >> level) * max(1, depth >> level) * bpp for level in range(mips))
        if data is None:
            data = bytes(count)
        if len(data) != count or min(size) <= 0 or mips < 1:
            raise ValueError('invalid texture shape or initialization size')
        self.spec['textures'][name] = dict(w=size[0], h=size[1], fmt=fmt, mips=mips, file=self.file(data))
        if len(size) == 3:
            self.spec['textures'][name].update(type=7, d=depth)

    def compile(self, source, *, incomplete_library=False, metal_adapter=None, **defines):
        key = source, tuple(sorted(defines.items())), incomplete_library, str(metal_adapter)
        if key in self._compiled:
            return self._compiled[key]
        name = f'library_{len(self._compiled)}'
        output = self.directory / (name + '.metal')
        args = [self.slangc, source, '-target', 'metal', '-o', str(output)]
        if incomplete_library:
            args.append('-incomplete-library')
        args.extend(f'-D{k}={v}' for k, v in defines.items())
        result = subprocess.run(args, cwd=ROOT / 'liquidglass', capture_output=True, text=True, timeout=120)
        (self.directory / (name + '.compile.txt')).write_text(result.stdout + result.stderr, encoding='utf-8')
        if result.returncode:
            raise RuntimeError('Slang compilation failed: ' + result.stderr)
        if metal_adapter is not None:
            output.write_text(output.read_text(encoding='utf-8') + '\n' + Path(metal_adapter).read_text(encoding='utf-8'), encoding='utf-8')
        self.spec['ours_srcs'][name] = output.name
        self._compiled[key] = name
        return name

    def pipeline(self, source, fragment, *, vertex='fixed_vert', formats=(80, 115), masks=(15, 0), blend=None, **defines):
        if source == 'lg_metal_sdf.slang' and self.generic:
            return self.generic_pipeline(defines, formats, blend)
        library = self.compile(source, **defines)
        key = (library, fragment, vertex, tuple(formats), tuple(masks), tuple(blend or ()))
        if key in self._pipelines:
            return self._pipelines[key]
        name = f'pipeline_{len(self._pipelines)}'
        p = dict(lib=library, vlib=self.vertex_library, vs=vertex, fs=fragment, vattrs=VERTEX_ATTRIBUTES,
                 vstride=48, vbuf=1, fmts=list(formats), masks=list(masks))
        if blend:
            p['blends'] = [blend] + [None] * (len(formats) - 1)
        self.spec['pipelines'][name] = p
        self._pipelines[key] = name
        return name

    def generic_pipeline(self, defines, formats, hardware):
        """Explicit generic selection, equivalent to CA_FORCE_GENERIC_SHADERS for these draws.

        An asynchronous caller can select this per pipeline while compilation is
        pending. No elapsed frame-count heuristic is used to infer readiness.
        """
        self._prepare_generic_resources()
        src, shape, fx = (defines.get(k, 0) for k in ('LG_SRC', 'LG_SHAPE', 'LG_FX'))
        blend = defines.get('LG_BLEND', 0) or 62
        image = 11 if src == 1 else {0: 20, 4: 21, 5: 22}[shape] if src == 2 else defines.get('LG_IMGFN', 0)
        constants = dict(fc_texture_function=fx or (1 if src else 0), fc_blend_function=blend,
                         fc_image_count=1 if src else 0, fc_image_function0=image,
                         fc_plane_count0=int(src == 4), fc_texcoord_count0=int(src in (1, 2, 4)),
                         fc_memoryless_index0=defines.get('LG_MEMLESS', 1) + 1 if src == 3 else 0,
                         fc_dest_index=defines.get('LG_DEST', 0), fc_unbounded_range=defines.get('LG_UNBOUNDED', 0))
        if fx in (51, 63):
            texture_backdrop = fx == 63 or defines.get('LG_BACKDROP', 0)
            constants.update(fc_image_count=2, fc_plane_count1=int(texture_backdrop),
                             fc_texcoord_count1=int(texture_backdrop), fc_memoryless_index1=0 if texture_backdrop else 2)
        hardware_function = 62
        if hardware:
            hardware_function = {(1, 5, 1, 5, 0, 0): 3, (0, 4, 0, 4, 0, 0): 8,
                                 (1, 1, 0, 1, 0, 0): 22}[tuple(hardware)]
        vertex_config = bytes((constants['fc_texcoord_count0'], constants.get('fc_texcoord_count1', 0), 0, 0))
        return self.generic_program_pipeline(constants, formats, hardware_blend=hardware_function,
                                             vertex_config=vertex_config)

    def generic_program_pipeline(self, constants, formats, *, hardware_blend=62,
                                 vertex_config=None, base_color=False):
        """Submit a source-derived generic program and its externally supplied resources.

        Color opcodes and selectors use the native function-constant names accepted
        by lg_generic.build_config; draw() accepts their actual resource buffers.
        """
        self._prepare_generic_resources()
        config = G.build_config(constants, hardware_blend=hardware_blend)
        if vertex_config is None:
            vertex_config = bytes((config[13], config[29], config[32], 0))
        else:
            vertex_config = bytes(vertex_config)
        G.validate_generic_config(config, len(formats), vertex_config)
        key = ('generic', config, tuple(formats), vertex_config, bool(base_color))
        if key in self._pipelines:
            return self._pipelines[key]
        name = f'pipeline_{len(self._pipelines)}'
        vl = self.compile('lg_metal_generic.slang', LG_VERT=1, LG_ATTS=len(formats), LG_BASE_COLOR=int(base_color))
        fl = self.compile('lg_metal_generic.slang', LG_VERT=0, LG_ATTS=len(formats))
        self.spec['pipelines'][name] = dict(lib=fl, vlib=vl, vs='generic_vert', fs='generic_frag',
            novd=True, vattrs=[], vlayouts=[], fmts=list(formats), masks=[15] * len(formats))
        self._generic_configs[name] = config, vertex_config
        self._pipelines[key] = name
        return name

    def sdf_pipeline(self, *, src=2, shape=4, fx=0, blend=0, dest=0, formats=(80, 115), hardware_blend=None, **extra):
        name = self.pipeline('lg_metal_sdf.slang', 'sdf_frag', formats=formats,
                             masks=(15, 0) if dest == 0 else (0, 15), blend=hardware_blend,
                             LG_HALF=1, LG_SRC=src, LG_SHAPE=shape, LG_FX=fx, LG_BLEND=blend, LG_DEST=dest, **extra)
        if dest == 1 and hardware_blend and not self.generic:
            self.spec['pipelines'][name]['blends'] = [None, hardware_blend]
        return name

    def draw(self, pipeline, vertex_data, indices, uniforms, *, origin=(0, 0), size=None,
             texmat=IDENTITY, textures=(), samplers=(), scissor=None, generic_buffers=()):
        size = self.size if size is None else size
        d = dict(pipeline=pipeline, prim=3,
                 vbufs=[dict(index=1, file=self.file(vertex_data)),
                        dict(index=2, file=self.file(struct.pack('<16f', *H.projection_matrix(origin, size)))),
                        dict(index=3, file=self.file(struct.pack('<%df' % len(texmat), *texmat)))],
                 fbufs=[dict(index=1, file=self.file(uniforms)), dict(index=2, file=self.file(struct.pack('<2f', 0, 0))),
                        dict(index=6, file=self.file(struct.pack('<e', 1)))],
                 ftexs=[dict(index=index, tex=name) for index, name in textures],
                 fsamplers=[dict(index=s[0], min=s[2] if len(s) > 2 else 1, mag=s[2] if len(s) > 2 else 1,
                                mip=s[1], s=0, t=0, r=0) for s in samplers],
                 viewport=[0, 0, *size, 0, 1], scissor=list(scissor or (0, 0, *size)))
        d.update(idx=self.file(struct.pack('<%dH' % len(indices), *indices)), itype=0, icount=len(indices))
        if pipeline in self._generic_configs:
            fragment_config, vertex_config = self._generic_configs[pipeline]
            actual_buffers = {}
            for stage,index,data in generic_buffers:
                key = (stage,index)
                if key not in GR.DISABLED_BUFFERS or key in actual_buffers:
                    raise ValueError(f'invalid or repeated generic buffer {key}')
                if not data:
                    raise ValueError(f'empty generic buffer {key}')
                actual_buffers[key] = bytes(data)
            required_buffers, required_textures = GR.required_bindings(fragment_config, vertex_config, uniforms)
            missing_buffers = required_buffers.keys() - actual_buffers.keys()
            supplied = {binding['index'] for binding in d['ftexs']}
            missing_textures = required_textures - supplied - {9}
            if missing_buffers or missing_textures:
                raise ValueError(f'missing active generic resources: buffers={sorted(missing_buffers)}, textures={sorted(missing_textures)}')
            for key,length in required_buffers.items():
                if len(actual_buffers[key]) < length:
                    raise ValueError(f'generic buffer {key} requires at least {length} bytes')
            for binding in d['ftexs']:
                expected = GR.TEXTURE_TYPES.get(binding['index'])
                descriptor = self.spec['textures'][binding['tex']]
                if expected is not None and descriptor.get('type', 2) != expected:
                    raise ValueError(f'generic texture {binding["index"]} requires type {expected}')
            d['fbufs'].append(dict(index=0, file=self.file(fragment_config)))
            d['vbufs'].append(dict(index=0, file=self.file(vertex_config)))
            d['fbufs'].append(dict(index=5, file=self.file(struct.pack('<H', 0x2004))))
            for key,(_,device) in GR.DISABLED_BUFFERS.items():
                if key in actual_buffers:
                    identity = key, actual_buffers[key]
                    if identity not in self._generic_buffer_files:
                        self._generic_buffer_files[identity] = self.file(actual_buffers[key])
                    file = self._generic_buffer_files[identity]
                else:
                    file = self._generic_disabled_buffers[key]
                d['vbufs' if key[0] == 'v' else 'fbufs'].append(dict(index=key[1], file=file, device=device))
            d['ftexs'].extend(dict(index=slot, tex='generic_noise' if slot==9 else
                                  'generic_placeholder_cube' if kind==7 else 'generic_placeholder')
                              for slot,kind in GR.TEXTURE_TYPES.items() if slot not in supplied)
            supplied = {binding['index'] for binding in d['fsamplers']}
            d['fsamplers'].extend(dict(index=slot, min=0, mag=0, mip=0, s=0, t=0, r=0) for slot in (0,1) if slot not in supplied)
        elif generic_buffers:
            raise ValueError('generic buffers require a generic pipeline')
        return d

    def render_pass(self, name, target, draws, *, second=None, extent=None, clear=None, second_clear=None):
        td = self.spec['textures'][target]
        size = (td['w'], td['h'])
        atts = [dict(texture=target, fmt=td['fmt'], load=1 if clear is None else 2,
                     clear=clear or (0, 0, 0, 0), out='out_' + name + '.bin')]
        if second:
            atts.append(dict(texture=second, fmt=self.spec['textures'][second]['fmt'],
                             load=1 if second_clear is None else 2, clear=second_clear or (0, 0, 0, 0),
                             out='out_' + name + '_attachment1.bin'))
        width, height = extent or size
        self.spec['steps'].append(dict(kind='render', name=name, **{'pass': dict(w=width, h=height, atts=atts, draws=draws)}))

    def glass(self, material, frames, *, cached_sdf=False):
        if material['gb'] is None:
            raise NotImplementedError('backdrop-less material rendering is pending')
        gb = {k: numeric(v) for k, v in material['gb'].items() if v is not None and k != 'inputSourceSublayerName'}
        for key in tuple(gb):
            if key.endswith('FillColor'):
                gb[key] = H.premultiply(gb[key])
        corner, smoothness, oval = (material[k] for k in ('corner', 'smoothness', 'ovalization'))
        effect = material['output']
        x0, y0 = min(f[0] for f in frames), min(f[1] for f in frames)
        bounds = (x0, y0, max(f[0] + f[2] for f in frames) - x0, max(f[1] + f[3] for f in frames) - y0)
        region = H.backdrop_group_region(bounds, material['margin'], frames, smoothness + effect['maximum'], gb)
        # A layer can move completely outside its output. The extracted group
        # domain already includes the optical and SDF outsets.
        if min(H._rect_intersect(region, (0, 0, *self.size))[2:]) <= 0:
            self.metadata = {'capture': None, 'pyramid': None, 'sdf_cache': None}
            return
        cap = H.capture_plan(bounds, material['margin'], material['scale'], self.size, gb, region=region)
        if cap is None:
            # The face and key/fill layers are independent of the backdrop capture.
            self.glass_foreground(material, frames, bounds, None, [])
            self.metadata = {'capture': None, 'pyramid': None, 'gb': None, 'sdf_cache': None}
            return
        self.texture('capture', cap['texture_size'])
        capture_draws = []
        if cap['taps']:
            taps = int(cap['shader'].rsplit('_', 1)[1])
            cp = self.pipeline('lg_metal_blur.slang', 'capture_frag', vertex='std_vert1', formats=(80,), masks=(15,),
                               LG_HALF=1, LG_KERNEL=3, LG_TAPS=taps)
            cu = H.downsample_uniforms(cap, self.size)
        else:
            cp = self.pipeline('lg_metal_sdf.slang', 'sdf_frag', formats=(80,), masks=(15,),
                               LG_HALF=1, LG_ATTS=1, LG_SRC=4, LG_FX=0, LG_BLEND=0, LG_DEST=0)
            cu = uber()
        for (X0, Y0, X1, Y1), (U0, V0, U1, V1) in cap['quads']:
            ps = rectangle((X0, Y0, X1 - X0, Y1 - Y0))
            uv = rectangle((U0, V0, U1 - U0, V1 - V0))
            capture_draws.append(self.draw(cp, vertices(ps, uv), [0, 1, 2, 2, 3, 0], cu,
                                           origin=cap['surface_bounds'][:2], size=cap['texture_size'],
                                           texmat=tuple(cap['texture_matrix']) + (1, 1, 0, 0),
                                           textures=[(3, 'background')], samplers=[(0, 0)]))
        self.render_pass('capture', 'capture', capture_draws, extent=cap['pass_extent'], clear=(0, 0, 0, 0))
        pyramid = H.blur_pyramid_plan(cap, H.group_blur_radii(gb))
        if pyramid is None:
            source, scale, source_size, source_origin = 'capture', cap['scale'], cap['texture_size'], cap['surface_bounds'][:2]
        else:
            source, scale, source_size, source_origin = 'pyramid', pyramid['sample_scale'], pyramid['texture_size'], pyramid['origin']
            self.texture('pyramid', source_size, mips=pyramid['mip_count'])
            copy_lib = self.compile('lg_metal_blur.slang', LG_KERNEL=1)
            down_lib = self.compile('lg_metal_blur.slang', LG_KERNEL=4)
            p = pyramid['copy']
            dispatches = [dict(kernel=dict(lib=copy_lib, fn='lg_blur_copy_base_mip'),
                               textures=[dict(index=0, tex='capture'), dict(index=1, tex='pyramid', level=max(0, p['dst_1_level'] - 1)),
                                         dict(index=2, tex='pyramid', level=p['dst_1_level'])],
                               buffers=[dict(index=0, file=self.file(H.pack_blur_copy_uniforms(p)))], groups=p['groups'], tpg=p['threads'])]
            for p in pyramid['downsample']:
                dispatches.append(dict(kernel=dict(lib=down_lib, fn='lg_blur_downsample_agx2'),
                                       textures=[dict(index=0, tex='pyramid'), dict(index=1, tex='pyramid', level=p['dst_level'])],
                                       buffers=[dict(index=0, file=self.file(H.pack_blur_downsample_uniforms(p)))],
                                       samplers=[dict(index=0, min=1, mag=1, mip=1, addr=0)], groups=p['groups'], tpg=p['threads']))
            self.spec['steps'].append(dict(kind='compute', name='pyramid', **{'pass': dict(dispatches=dispatches,
                                               outs=[dict(tex='pyramid', file='out_pyramid.bin')])}))
        cache = self.cached_sdf_surface(material, frames, gb) if cached_sdf else None
        if len(frames) > 1 or cache is not None:
            pad, maxd = H.sdf_padding(H.FX_OUTPUT, effect, smoothness=smoothness)
            if cache is not None:
                sp = cache
            else:
                sp = H.sdf_offscreen_plan(region, frames, smoothness + effect['maximum'], cap['capture_rect'], gb)
                self.texture('glass_sdf', sp['texture_size'], fmt=115)
                self.texture('glass_sdf_aux', sp['texture_size'], fmt=115)
                sd = self.element_draws(material, frames, pad, maxd, origin=sp['origin'], size=sp['texture_size'], formats=(115, 115))
                self.render_pass('sdf', 'glass_sdf', sd, second='glass_sdf_aux', extent=sp['pass_extent'], clear=(0, 0, 0, 0))
            F = H.glass_background_uniforms(gb, scale, source_size, sdf=False, source_scale1=1, source_texture_size1=sp['texture_size'])
            source_bounds = pyramid['bounds'][2:] if pyramid else cap['surface_bounds'][2:]
            pos, uv0, uv1 = H.glass_background_quad(gb, source_origin, source_bounds, sp['origin'], scale)
            gp = self.pipeline('lg_metal_glass.slang', 'lg_' + F['shader'], vertex='variable_blur_vert',
                               formats=(80, 115), masks=(15, 0), blend=[1, 5, 1, 5, 0, 0], LG_HALF=1, LG_SDF=0)
            texmat = (1 / source_size[0], 1 / source_size[1], 0, 0,
                      1 / sp['texture_size'][0], 1 / sp['texture_size'][1], 0, 0)
            draws = [self.draw(gp, vertices(pos, uv0, uv1), [0, 1, 2, 2, 3, 0], H.pack_glass_background_lph(F),
                               texmat=texmat, textures=[(3, source), (4, 'glass_sdf')], samplers=[(0, 2), (1, 1)])]
        else:
            fx, fy, fw, fh = frames[0]
            F = H.glass_background_uniforms(gb, scale, source_size)
            su = H.sdf_element_uniforms(fw, fh, radius=corner, ovalization=oval, outset=0)
            _, inner = H.sdf_padding(H.FX_OUTPUT, effect, smoothness=smoothness)
            geo = H.sdf_bounds_geometry(fw, fh, corner, outset=0, max_dist=min(inner, 4096),
                                        shadow_grow=float(H.f32(2 * gb.get('inputShadowRadius', 25))),
                                        shadow_offset=gb.get('inputShadowOffset', (0, 10)), surface=True)
            positions = [(fx + x, fy + y) for y in geo['ys'] for x in geo['xs']]
            sdf_uv = [(x, y) for y in geo['sy'] for x in geo['sx']]
            src_uv = [H.sdf_src_uv(tuple(float(H.f32(x)) for x in p), scale, source_origin, source_size) for p in positions]
            vp = vertices(positions, sdf_uv, src_uv)
            gp = self.pipeline('lg_metal_glass.slang', 'lg_' + F['shader'], vertex='sdf_filter_vert',
                               formats=(80, 115), masks=(15, 0), blend=[1, 5, 1, 5, 0, 0], LG_HALF=1, LG_SDF=1)
            draws = []
            for quads, mode in geo['draws']:
                sfu = bytearray(H.pack_sdf_fragment_uniforms(su))
                struct.pack_into('<f', sfu, 8, mode)
                draws.append(self.draw(gp, vp, H.quads_to_triangles(quads), bytes(sfu) + H.pack_glass_background_lph(F),
                                       textures=[(3, source)], samplers=[(0, 2)]))
        # Render clipping uses the filter DOD, not the larger AA-rounded backdrop damage region.
        # This distinction is observable just outside inactive glass when marginWidth is zero.
        clipped = H._rect_intersect(H.glass_dod(bounds, gb, cap['backdrop_rect']), (0, 0, *self.size))
        clip = H.aa_round(clipped, antialias=False)
        for draw in draws:
            draw['scissor'] = list(clip)
        self.glass_foreground(material, frames, bounds, cache, draws)
        self.metadata = {'capture': cap, 'pyramid': pyramid, 'gb': F, 'sdf_cache': cache}

    def glass_foreground(self, material, frames, bounds, cache, draws):
        corner, smoothness, oval = (material[k] for k in ('corner', 'smoothness', 'ovalization'))
        # Keep CA's main-pass grouping. Tint insertion necessarily interrupts that pass for its offscreens.
        if material.get('tinted_layers'):
            self.render_pass('glass', 'target', draws, second='attachment1')
            main_draws = self.tint_group(material, frames, cache=cache)
        else:
            main_draws = list(draws)
        draws = []
        fblend = vcm(material['vcm_face'])
        for element, (fx, fy, fw, fh) in zip(material['elements'], frames, strict=True):
            face = H.round_rect_fill(fx, fy, fw, fh, element['cornerRadius'],
                                     continuous=element['cornerCurve'] != 'circular')
            if face is None:
                # fill_round_rect dispatches fill_rect when the rounding is invisible.
                draws.append(self.draw(self.sdf_pipeline(src=0, blend=43),
                                       vertices(rectangle((fx, fy, fw, fh))),
                                       [0, 1, 2, 2, 3, 0], uber(blend=fblend)))
                continue
            xs, ys = face['xs'], face['ys']
            positions = [(x, y) for y in ys for x in xs]
            uv = [(u, v) for v in face['vs'] for u in face['us']]
            image = struct.pack('<4f', *face['image_arg0'], 0, 0)
            draws.extend([self.draw(self.sdf_pipeline(src=0, blend=43), vertices(positions, uv),
                                    H.quads_to_triangles([5, 6, 10, 9]), uber(blend=fblend)),
                          self.draw(self.sdf_pipeline(src=1, blend=43), vertices(positions, uv),
                                    H.quads_to_triangles(H.NINE_CORNERS_4 + H.NINE_EDGES_CENTRE_4[:16]), uber(image=image, blend=fblend))])
        main_draws.extend(draws)
        kfh = {k: numeric(v) for k, v in material['kfh'].items()}
        pad, maxd = H.sdf_padding(H.FX_KEY_FILL, kfh, smoothness=smoothness)
        if cache is not None:
            positions = rectangle((*cache['origin'], *cache['texture_size']))
            uv = rectangle((0, 0, *cache['texture_size']))
            u = uber(blend=vcm(material['vcm_highlight']), effect=H.key_fill_highlight_params(kfh))
            clip = self.sdf_dod(frames, pad)
            draws = [self.draw(self.sdf_pipeline(src=4, fx=66, blend=43), vertices(positions, uv),
                                [0, 1, 2, 2, 3, 0], u, textures=[(3, 'glass_sdf')], samplers=[(0, 0)],
                                texmat=(1 / cache['texture_size'][0], 1 / cache['texture_size'][1], 0, 0, 1, 1, 0, 0),
                                scissor=H._rect_intersect(clip, (0, 0, *self.size)))]
        elif len(frames) > 1:
            draws = self.element_draws(material, frames, pad, maxd, dest=1)
            grow = pad + 1
            positions = rectangle((bounds[0] - grow, bounds[1] - grow, bounds[2] + 2 * grow, bounds[3] + 2 * grow))
            u = uber(blend=vcm(material['vcm_highlight']), effect=H.key_fill_highlight_params(kfh))
            draws.append(self.draw(self.sdf_pipeline(src=3, fx=66, blend=43), vertices(positions),
                                   [0, 1, 2, 2, 3, 0], u))
        else:
            fx, fy, fw, fh = frames[0]
            su = H.sdf_element_uniforms(fw, fh, radius=corner, ovalization=oval, outset=min(pad, 4096))
            geo = H.sdf_bounds_geometry(fw, fh, corner, outset=min(pad, 4096), max_dist=min(maxd, 4096), surface=False)
            positions = [(fx + x, fy + y) for y in geo['ys'] for x in geo['xs']]
            uv = [(x, y) for y in geo['sy'] for x in geo['sx']]
            u = uber(image=H.pack_sdf_fragment_uniforms(su), blend=vcm(material['vcm_highlight']), effect=H.key_fill_highlight_params(kfh))
            draws = [self.draw(self.sdf_pipeline(src=2, shape=4 if image_fn == 0x15 else 0, fx=66, blend=43),
                               vertices(positions, uv), H.quads_to_triangles(quads), u)
                     for quads, image_fn in geo['draws']]
        main_draws.extend(draws)
        self.render_pass('final', 'target', main_draws, second='attachment1', second_clear=(0, 0, 0, 0))


    @staticmethod
    def sdf_dod(frames, pad):
        rectangles = [T.element_dod((0, 0, w, h), T.Xf(tx=x, ty=y), T.Xf(), pad) for x, y, w, h in frames]
        x, y = min(r[0] for r in rectangles), min(r[1] for r in rectangles)
        return (x, y, max(r[0] + r[2] for r in rectangles) - x, max(r[1] + r[3] for r in rectangles) - y)

    def cached_sdf_surface(self, material, frames, gb):
        """SDFElementGroupNode::retain_surface @0x18a85bae4: child DOD+1, shadow union,64-pixel allocation."""
        pads = [H.sdf_padding(H.FX_OUTPUT, material['output'], smoothness=material['smoothness'])[0],
                H.sdf_padding(H.FX_KEY_FILL, material['kfh'], smoothness=material['smoothness'])[0]]
        pads += [H.sdf_padding(H.FX_FILL, smoothness=node['props']['smoothness'])[0]
                 for node in material.get('sdf_layers', ()) if node['props'].get('effect', {}).get('class') == 'CASDFFillEffect']
        pad = max(pads)
        x, y, w, h = T.bounds_inset(self.sdf_dod(frames, pad), -1, -1)
        dx, dy = (int(v) for v in gb.get('inputShadowOffset', (0, 10)))
        bounds = (x + min(dx, 0), y + min(dy, 0), w + abs(dx), h + abs(dy))
        size = tuple((v + 63) & ~63 for v in bounds[2:])
        self.texture('glass_sdf', size, fmt=115)
        self.texture('glass_sdf_aux', size, fmt=115)
        draws = self.element_draws(material, frames, pad, 4096, origin=bounds[:2], size=size, formats=(115, 115))
        self.render_pass('sdf_cache', 'glass_sdf', draws, second='glass_sdf_aux', clear=(0, 0, 0, 0))
        return dict(origin=bounds[:2], texture_size=size, pass_extent=size, bounds=bounds, pad=pad)

    def element_draws(self, material, frames, pad, maxd, *, origin=(0, 0), size=None, formats=(80, 115), dest=0):
        size = self.size if size is None else size
        draws = []
        for i, (element, (fx, fy, fw, fh)) in enumerate(zip(material['elements'], frames, strict=True)):
            corner = element['cornerRadius']
            continuous = element['cornerCurve'] != 'circular'
            su = H.sdf_element_uniforms(fw, fh, radius=corner, continuous=continuous,
                                        ovalization=element['props']['gradientOvalization'], outset=min(pad, 4096))
            geo = H.sdf_bounds_geometry(fw, fh, corner, continuous=continuous, outset=min(pad, 4096), max_dist=4096, surface=False)
            positions = [(fx + x, fy + y) for y in geo['ys'] for x in geo['xs']]
            uv = [(x, y) for y in geo['sy'] for x in geo['sx']]
            blend = [max(material['smoothness'], 1e-4)] if i else []
            u = uber(image=H.pack_sdf_fragment_uniforms(su), blend=blend)
            for quads, image_fn in geo['draws']:
                pipeline = self.sdf_pipeline(src=2, shape=4 if image_fn == 0x15 else 0, blend=57 if i else 0,
                                             dest=dest, formats=formats)
                draws.append(self.draw(pipeline, vertices(positions, uv), H.quads_to_triangles(quads), u, origin=origin, size=size))
        return draws

    def tint_group(self, material, frames, *, cache=None):
        if len(frames) != 1 or len(material['tinted_layers']) != 1:
            raise NotImplementedError('multiple-element/gradient tint group integration is pending')
        node = material['tinted_layers'][0]
        gradient = node['props']['effect']
        masks = [n for n in material['sdf_layers'] if n['props'].get('effect', {}).get('class') == 'CASDFFillEffect']
        if len(masks) != 1:
            raise NotImplementedError('tint mask ownership is ambiguous in this material')
        mask = masks[0]
        colors = [numeric(c) for c in gradient['colors']]
        distances = gradient['distances']
        surfaces = T.tint_surfaces(frames[0], distances, colors, self.size,
                                    gradient_smoothness=node['props']['smoothness'], fill_smoothness=mask['props']['smoothness'],
                                    fill_cache_pad=cache['pad'] if cache else None)
        M, G = surfaces['mask'], surfaces['group']
        mt, gt = surfaces['mask_texture'], surfaces['group_texture']
        for name, size, fmt in [('tint_mask', mt, 80), ('tint_mask_aux', mt, 115), ('tint_group', gt, 80), ('tint_backdrop', gt, 115)]:
            self.texture(name, size, fmt=fmt)
        cmap = C.configure(colors, distances, gradient['interpolationPoints'], bool(gradient['premultiplied']))
        ramp, _ = C.create_color_map(cmap)
        self.texture('tint_ramp', (256, 1), fmt=115, data=C.to_half_texture(ramp).tobytes())
        fx, fy, fw, fh = frames[0]

        def effect_draws(effect, pad, maximum, size, origin, *, blend=(), textures=(), samplers=(), scissor=None):
            su = H.sdf_element_uniforms(fw, fh, radius=material['corner'], ovalization=material['ovalization'], outset=min(pad, 4096))
            geo = H.sdf_bounds_geometry(fw, fh, material['corner'], outset=min(pad, 4096), max_dist=min(maximum, 4096), surface=False)
            pos = [(fx + x, fy + y) for y in geo['ys'] for x in geo['xs']]
            uv = [(x, y) for y in geo['sy'] for x in geo['sx']]
            u = bytearray(uber(image=H.pack_sdf_fragment_uniforms(su), blend=blend))
            if effect == 59:
                params = H.fill_params({'color': numeric(mask['props']['effect']['color'])})
                struct.pack_into('<8e', u, 208, *params)
            else:
                params = H.gradient_params([float(H.f32(v)) for v in distances], effect_offset=node['props']['effectOffset'])
                struct.pack_into('<4f4e', u, 208, *params)
            return [self.draw(self.sdf_pipeline(src=2, shape=4 if image_fn == 0x15 else 0, fx=effect,
                                               blend=42 if effect == 60 else 0),
                              vertices(pos, uv), H.quads_to_triangles(quads), bytes(u), origin=origin, size=size,
                              textures=textures, samplers=samplers, scissor=scissor)
                    for quads, image_fn in geo['draws']]

        pad, maximum = H.sdf_padding(H.FX_FILL, smoothness=mask['props']['smoothness'])
        if cache is None:
            md = effect_draws(59, pad, maximum, mt, M[:2], scissor=(0, 0, M[2], M[3]))
        else:
            params = H.fill_params({'color': numeric(mask['props']['effect']['color'])})
            positions = rectangle((*cache['origin'], *cache['texture_size']))
            uv = rectangle((0, 0, *cache['texture_size']))
            md = [self.draw(self.sdf_pipeline(src=4, fx=59), vertices(positions, uv), [0, 1, 2, 2, 3, 0],
                            uber(effect=params), size=mt, origin=M[:2], textures=[(3, 'glass_sdf')], samplers=[(0, 0)],
                            texmat=(1 / cache['texture_size'][0], 1 / cache['texture_size'][1], 0, 0, 1, 1, 0, 0),
                            scissor=(0, 0, M[2], M[3]))]
        self.render_pass('tint_mask', 'tint_mask', md, second='tint_mask_aux', clear=(0, 0, 0, 0), extent=surfaces['mask_extent'])
        gd = []
        # In-place backdrop: target copy into attachment1, then the empty group attachment0 source-over.
        for memoryless in (False, True):
            source_rect = G if memoryless else (0, 0, *self.size)
            source_size = gt if memoryless else self.size
            uv = rectangle((G[0] - source_rect[0], G[1] - source_rect[1], G[2], G[3]))
            pipeline = self.sdf_pipeline(src=3 if memoryless else 4, dest=1,
                                          hardware_blend=[1, 5, 1, 5, 0, 0] if memoryless else None,
                                          LG_MEMLESS=0, LG_UNBOUNDED=1)
            gd.append(self.draw(pipeline, vertices(rectangle(G), uv, color=(0, 0, 0, 0)),
                                 [0, 1, 2, 2, 3, 0], uber(), origin=G[:2], size=gt,
                                 texmat=(1 / source_size[0], 1 / source_size[1], 0, 0, 1, 1, 0, 0),
                                 textures=[] if memoryless else [(3, 'target')], samplers=[] if memoryless else [(0, 0, 0)],
                                 scissor=(0, 0, *surfaces['group_extent'])))
        inputs = next(f['inputs'] for f in node['filters'] if f['type'] == 'vibrantColorMatrix')
        matrix = vcm({'m': inputs['inputColorMatrix']['matrix'], 'clamp': inputs['inputClamp'], 'preserveHue': inputs['inputClampPreserveHue']})
        pad, maximum = H.sdf_padding(H.FX_GRADIENT, {'locations': distances, 'colors': colors}, smoothness=node['props']['smoothness'])
        gd.extend(effect_draws(60, pad, maximum, gt, G[:2], blend=matrix, textures=[(4, 'tint_ramp')],
                              samplers=[(1, 0)], scissor=(0, 0, G[2], G[3])))
        gd.extend(self.composite_draws('tint_mask', M, G, size=gt, origin=G[:2], dest_in=True))
        self.render_pass('tint_group', 'tint_group', gd, second='tint_backdrop', clear=(0, 0, 0, 0),
                          second_clear=(0, 0, 0, 0), extent=surfaces['group_extent'])
        return self.composite_draws('tint_group', G, (0, 0, *self.size))

    def composite_draws(self, source, source_rect, clip, *, size=None, origin=(0, 0), dest_in=False):
        td = self.spec['textures'][source]
        pieces = T.combine_draws(source_rect, (td['w'], td['h']), clip, transparent_outside=dest_in)
        blend = [0, 4, 0, 4, 0, 0] if dest_in else [1, 5, 1, 5, 0, 0]
        draws = []
        for piece in pieces:
            for r in piece.get('rects', [piece.get('rect')]):
                if r is None:
                    continue
                pos = rectangle((r[0], r[1], r[2] - r[0], r[3] - r[1]))
                uv = piece.get('tex')
                uv = rectangle((uv[0], uv[1], uv[2] - uv[0], uv[3] - uv[1])) if uv else None
                pipeline = self.sdf_pipeline(src=4 if piece['tf'] else 0, fx=piece['tf'], hardware_blend=blend)
                draws.append(self.draw(pipeline, vertices(pos, uv, color=piece['color']), [0, 1, 2, 2, 3, 0], uber(),
                                       origin=origin, size=size,
                                       texmat=(*piece.get('texmat', (1, 1)), 0, 0, 1, 1, 0, 0),
                                       textures=[(3, source)] if piece['tf'] else [], samplers=[(0, 0, 0)] if piece['tf'] else []))
        return draws

    def measure_luma(self, *, filtered=True, oracle=False, disable_compute=False, disable_tile=False,
                     source_edr=1.0, context_edr=1.0, gamma=2.2):
        """Measure the generated source with native compute→tile→mip recovery.

        The returned metadata separates acceptance from actual completion. The
        callback uses its submission-captured EDR factor. Scheduling/cadence and
        observer delivery belong to the scene owner, not this synchronous encoder.
        """
        pyramid = self.metadata['pyramid']
        source = 'pyramid' if filtered and pyramid is not None else 'capture'
        td = self.spec['textures'][source]
        level = L.source_sample_level(pyramid_n_mips=td['mips'] if source == 'pyramid' else None)
        logical = pyramid['bounds'][2:] if source == 'pyramid' else self.metadata['capture']['surface_bounds'][2:]
        plan = L.dispatch_plan((0, 0, *logical), level)
        first = self.compile('lg_metal_luma.slang', LG_LUMA=1)
        second = self.compile('lg_metal_luma.slang', LG_LUMA=2)
        tile = self.compile('lg_metal_luma_tile.slang', incomplete_library=True,
                            metal_adapter=ROOT / 'liquidglass/native/lg_luma_tile_adapter.metal')
        copies = [self.pipeline('lg_metal_luma_copy.slang', 'luma_copy_frag', formats=(80,), masks=(15,), LG_COPY_NOISE=n)
                  for n in (0, 1)]
        self.texture('luma_noise', (32,32), data=(ROOT / 'liquidglass/assets/lg_noise_bgra8.bin').read_bytes())
        extent = (td['w'],td['h']) if source == 'pyramid' else self.metadata['capture']['pass_extent']
        native = L.native_submission(source=source, size=logical, extent=extent, output='out_luma_sum.bin',
            metadata_output='out_luma_metadata.json', pyramid_n_mips=td['mips'] if source == 'pyramid' else None,
            source_flags94=2 if source == 'pyramid' else 0, source_edr=source_edr,context_edr=context_edr,gamma=gamma,
            average_library=first,sum_library=second,tile_library=tile,copy_pipeline=copies[0],noise_copy_pipeline=copies[1],
            noise_texture='luma_noise',disable_compute=disable_compute,disable_tile=disable_tile)
        native['name'] = 'luma'
        self.spec['steps'].append(native)
        uniforms = self.file(plan.pack())
        steps = [dict(kernel=dict(lib=first, fn='lg_compute_average_luma'),
                      textures=[dict(index=0, tex=source, level=level)], buffers=[dict(index=0, file=uniforms)],
                      buffer_objects=[dict(index=2, buffer='luma_groups')], groups=plan.groups[:2], tpg=plan.threads[:2]),
                 dict(kernel=dict(lib=second, fn='lg_compute_sum_luma'), textures=[], buffers=[dict(index=0, file=uniforms)],
                      buffer_objects=[dict(index=1, buffer='luma_groups'), dict(index=2, buffer='luma_sum')],
                      groups=(1, 1), tpg=(plan.sum_threads, 1))]
        if oracle:
            if disable_compute or disable_tile:
                raise ValueError('compute oracle is not a numerical oracle for the distinct recovery reductions')
            self.spec['apple_lib'] = '/System/Library/Frameworks/QuartzCore.framework/Versions/A/Resources/default.metallib'
            self.spec.setdefault('buffers', {}).update(luma_groups_apple={'length': plan.count * 16}, luma_sum_apple={'length': 16})
            native_steps = copy.deepcopy(steps)
            for step, function, shared in zip(native_steps, ('compute_average_luma', 'compute_sum_luma'),
                                               (32 * 32 * 16, plan.sum_threads * 16), strict=True):
                step['kernel'] = dict(lib='apple', fn=function)
                step['threadgroup_memory'] = [dict(index=0, length=shared)]
                for binding in step['buffer_objects']:
                    binding['buffer'] += '_apple'
            self.spec['steps'].append(dict(kind='compute', name='luma_apple', **{'pass': dict(dispatches=native_steps,
                                           buffer_outs=[dict(buffer='luma_sum_apple', file='out_luma_sum_apple.bin')])}))
        return plan

    def write(self):
        (self.directory / 'spec.json').write_text(json.dumps(self.spec, indent=2) + '\n', encoding='utf-8')
        return self.directory / 'spec.json'
