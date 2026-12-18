"""From NSGlassEffectView inputs to DesignLibrary's ResolvedConfiguration (cfg), Environment and composite.

Transcribed functions (arm64e, unslid):
  AppKit sub_184e165b4        _variant -> GlassMaterialProvider.Configuration (jump table 0x184d1f020)
  DesignLibrary sub_240974e60  resolved Options from Configuration.options (+ base/subvariant rules)
  DesignLibrary sub_2409737f8  EnvironmentFlags (ResolvedConfiguration.flags) from options, Environment, Configuration
  DesignLibrary sub_240921b10  Layers option set per ResolvedConfiguration.Base
  SwiftUICore 0x22e5a4b34      Material.ShapeMetrics.init(PathSet): minimumDistance / minimumDistanceOfLargestArea
  DesignLibrary sub_240980f38  dimensions = shapeMetrics ?? shapeDimensions
"""
MASK64 = (1 << 64) - 1

# AppKit _variant (0..20, others -> regular) -> Configuration.Base no-payload case (sub_184e165b4)
APPKIT_VARIANT = ['regular', 'regular', 'clear', 'dock', 'appIcons', 'widgets', 'text', 'avplayer', 'facetime',
                  'controlCenter', 'notificationCenter', 'monogram', 'bubbles', 'identity', 'focusBorder', 'keyboard',
                  'sidebar', 'abuttedSidebar', 'inspector', 'loupe', 'cartouchePopover']
# Configuration static values (once-initialisers behind the static getters): options preset by
# sub_24090f510(x2 = base, x3 = options): dock 2 (0x24090f4cc), controlCenter 2 (0x24090fca8), widgets 2 (0x24090f67c),
# appIcons 0, identity 0; focusBorder (payload case, static initialiser sub_24090fdf4 shared with focusPlatter):
# options 0x1001 (str x8 = 0x1001 at 0x24090ff1c: contentLensing | bit 12); text (initialiser at 0x24090f6a8):
# options 2 (0x24090f7bc / 0x24090f7dc); the others go through sub_24090fad0 / sub_24090f2f0 (options 0, runtime cfg
# captures).
CONFIG_DEFAULT_OPTIONS = {'dock': 2, 'controlCenter': 2, 'widgets': 2, 'focusBorder': 0x1001, 'text': 2}
# Configuration.Base no-payload cases (swift-dump order after the payload cases text/focusBorder/mix);
# stored as 0xc000000000000000 + 8*index (e.g. appIcons 0xc000000000000018 compared at 0x240973ae4)
CONFIG_BASE = ['regular', 'clear', 'dock', 'appIcons', 'widgets', 'avplayer', 'facetime', 'controlCenter',
               'notificationCenter', 'monogram', 'bubbles', 'identity', 'keyboard', 'sidebar', 'abuttedSidebar',
               'inspector', 'control', 'loupe', 'slider', 'camera', 'cartouchePopover', 'menu', 'siriSnippet',
               'carplayUltra']
# GlassMaterialProvider.Subvariant.Kind cases (dl_swiftdump.txt).  AppKit -[NSGlassEffectView set_subvariant:] stores an
# NSString; the Configuration builder (sub_184e1852c 0x184e18a7c..0x184e18b30) converts it with
# Subvariant.init(_: String) (DesignLibrary 0x24090c314), which returns the case index 1..33 for the case names below
# (string compares 0x24090c350..0x24090cd60) and nil (34) otherwise -> AppKit then leaves the subvariant at 0 (default).
SUBVARIANT_KINDS = ['default', 'lockscreenControls', 'lockscreenNotifications', 'homescreenClose', 'camera',
                    'posterSwitcher', 'homescreenResizeHandle', 'cursorAccessory', 'homescreenFolder', 'tab', 'track',
                    'focusedButtonFill', 'entryField', 'volumeSlider', 'customizeSheet', 'watchFacePhotos',
                    'watchFacePhotosMini', 'watchFaceFlowStencil', 'watchFaceFlowSolid', 'iOSNotificationCenter',
                    'watchPasscode', 'homescreenAppLibraryPod', 'menu', 'watchSmartStack',
                    'watchSmartStackAnimatedContent', 'siriSnippet', 'alarmSlider', 'mapsSign', 'sheet',
                    'messagesTapback', 'cluster', 'secondaryCluster', 'watchDetuned', 'tvPortraitClock']


def subvariant_index(v):
    """AppKit _subvariant (string, or an already numeric Kind index) -> Configuration subvariant byte."""
    if v is None:
        return 0
    if isinstance(v, str):
        return SUBVARIANT_KINDS.index(v) if v in SUBVARIANT_KINDS[1:] else 0
    return int(v)


# ResolvedConfiguration.Base no-payload cases = dispatch `kind` (switch at 0x240942e54)
RESOLVED_BASE = ['identity', 'regular', 'notificationCenter', 'clear', 'chiclet', 'scrim', 'focusBorder',
                 'controlCenter', 'keyboard', 'dock', 'control', 'loupe', 'slider', 'camera', 'avplayer',
                 'cartouchePopover', 'monogram', 'track', 'tab', 'menu', 'siriSnippet', 'carplayUltra']

# Solarium* defaults (com.apple.SwiftUI suite) read by sub_240970680 into the Storage data (+0x00 UseHDRGainMultiply,
# +0x01 EnableKeyboardExteriorEffects, +0x02 EnableDockExteriorEffects, +0x03 EnableReducedShadowVibrancy,
# +0x04 ForceDarkShadow, +0x05 DisableFocusForegroundEffects, +0x08 HighlightWhite, +0x10 KeyboardUpdateRate,
# +0x18 NoBlurReducedFrost, +0x19 ContourGradient, +0x1a AllowHDR, +0x1b ForceFallback,
# +0x1c EnableHomeScreenExteriorEffects, +0x1d DisableOuterRefraction, +0x20 TextFrost, +0x25 TintMask,
# +0x26 IncreasedDiffusion); the Storage object keeps the data at +0x20 (locked) / +0x48 (unlocked copy).
# All unset on this Mac (task-1 report); the ones on this path are model inputs with those defaults:
SOLARIUM_DEFAULTS = {'EnableReducedShadowVibrancy': 0,   # sub_24096fce8 (+0x23/+0x4b) -> EnvironmentFlags bit 6
                     'IncreasedDiffusion': 0,            # sub_24096fe10 (+0x46/+0x6e) -> bit 24
                     'AllowHDR': 0,                      # sub_24096fd7c (+0x3a/+0x62) -> bit 15 unless set
                     'ForceDarkShadow': 0,               # sub_240921b10 (+0x24/+0x4c) -> Layers bit 13 instead of bit 0
                     'BackgroundFilter': 0}              # integerForKey("SolariumBackgroundFilter") (sub_240918eac
                                                         # 0x240918efc -> global 0x298f0e630) -> bit 7 unless == 2
# (SolariumUseDisplayAngle is a different key: boolForKey in sub_240915b54 -> global 0x298f0e660 = YES ? 2 : 0, the
#  default options of the static configurations built by sub_24090f2f0 (0x24090f410) / sub_24090fad0 (0x24090fbf0);
#  a launch-argument override did not change the traced options, see the report.)


def shape_metrics(rects):
    """Material.ShapeMetrics.init(_:) (SwiftUICore 0x22e5a4b34) over the path set's bounding sizes (w, h).
    Returns (minimumDistance, minimumDistanceOfLargestArea) or None for an empty set."""
    md, mx, best_area, mdla = float('inf'), float('-inf'), float('-inf'), float('-inf')
    for (w, h) in rects:
        a, b = abs(w), abs(h)
        mn = b if b < a else a                       # fcmp d2,d1 ; fcsel mi
        mxx = b if a <= b else a                     # fcmp d1,d2 ; fcsel ls
        if mn > mxx:
            continue
        area = mn * mxx
        if mn < md: md = mn
        if mx < mxx: mx = mxx
        if best_area < area:
            best_area = area; mdla = mn
    if not (md <= mx):
        return (0.0, 0.0)
    return (md, mdla)


def resolved_options(config_options, base, subvariant):
    """sub_240974e60 for no-payload Configuration bases."""
    o = config_options
    if base == 'regular':
        if subvariant == 0xc and (o & 0x4000):
            o &= ~0x4000
    elif base == 'clear':
        if subvariant in (0x14, 1):
            o |= 0x4000
        elif subvariant == 8:
            o |= 2
    return o


def env_flags(opt, env, base, config_options, tints=0, lum_fixed=False, S=SOLARIUM_DEFAULTS):
    """sub_2409737f8 (x0 = Configuration, x1 = Environment) -> EnvironmentFlags raw value. `base` is a no-payload
    Configuration.Base name, `opt` the resolved options (sub_240974e60)."""
    wa, aa = env['windowAppearsActive'] & 1, env['appearsActive'] & 1
    wbo, gmf = env['windowBackgroundIsOpaque'], env['glassMaterialForeground']
    o6 = opt & 0x40
    if wa:                                                          # 0x2409738c8
        x28 = 0x80002
        if aa:
            x8 = x28 + 5
            if o6: x28 = x8
            else: x28 = x8 if gmf == 0 else x28 + 1                 # csinc at 0x2409738f4
        else:
            x8 = x28 + 4
            if o6 or not (gmf & 1): x28 = x8
    else:
        if wbo == 1:
            if not aa: x28 = 4 if o6 else 0
            else: x28 = 5 if o6 else 1
        else:
            if not aa: x28 = (0x80000 | 4) if o6 else 0x80000
            else: x28 = (0x80001 | 4) if o6 else 0x80001
    if (opt & 0x200) or env['colorSchemeContrast'] == 1:            # 0x240973960 / ColorSchemeContrast.== 0x240973998
        x28 |= 0x01000008
    x8 = x28 | 0x800000 if env['buttonShapes'] else x28              # 0x240973a0c
    if (opt & 0x800) or env['rt'] == 1:
        x8 |= 0x01000010                                              # 0x240973a2c
    x24 = x8 | 0x20 if env['rm'] else x8
    x20 = x24 | 0x40 if S['EnableReducedShadowVibrancy'] else x24                      # sub_24096fce8
    if not (opt & 0x100):                                            # 0x240973a74..
        if (opt & 0x80) or S['BackgroundFilter'] != 2:              # 0x240973a78..0x240973a9c
            x20 |= 0x80
        x20 |= 0x100
    if tints or env['hasTintedElements'] == 1:                       # 0x240973ab8..
        x20 |= 0x40000
    if base in ('text', 'focusBorder'):                               # payload cases: top bits 0 / 1
        if base == 'text':
            x20 |= 0x400                                             # 0x240973ad8 (top == 0)
        x25 = x20
    else:
        k = CONFIG_BASE.index(base)
        word = (0xc000000000000000 + 8 * k) & MASK64
        if word in (0xc000000000000020, 0xc000000000000018):         # widgets / appIcons -> bit 10
            x20 |= 0x400
        x10 = (word + 0x3fffffffffffff80) & MASK64
        x11 = x20 | 0x200000 if ((1 << (x10 & 63)) & 0x10101) else x20  # control / loupe / slider -> bit 21
        x25 = x20 if x10 > 0x10 else x11
    idiom = env['idiom']
    if not (idiom <= 7 and ((1 << idiom) & 0xb2)):                   # 0x240973b3c..
        x25 |= (opt << 10) & 0x800
    if S['IncreasedDiffusion'] or env['diffusion'] == 1:                       # sub_24096fe10 / diffusion
        x25 |= 0x1000000
    w8 = (x25 >> 4) & 1 if (opt & 0x4000) else 1                     # 0x240973b7c
    if w8 == 0:
        x25 |= 0x10000
    if (x25 & 0x10000) and not (opt & 0x8000) and not lum_fixed:     # sub_24090f068: luminance != .fixed
        x25 |= 0x1000
    x25 |= ((opt >> 4) & 0x2000) | ((opt >> 1) & 0x400000)
    if env['lowPower'] & 1 or not S['AllowHDR']:                     # sub_24096fd7c
        x25 |= 0x8000
    x20 = x25 | 0x20000 if base == 'cartouchePopover' else x25       # sub_240913054(base, 0xc0000000000000a0)
    if base == 'appIcons' or (opt & 0x4000000):                      # sub_240913054(base, 0xc000000000000018)
        x20 |= 0x100000
    return x20 | (config_options & 0x2000000)


def layers_for(kind, env_flags_value=0, content_lensing=False, S=SOLARIUM_DEFAULTS, u40=0xc000000000, *, mix=None):
    """sub_240921b10 (x0 = kind / payload, x1 = the 40-bit base word, w4 = content lensing).
    x8 = ForceDarkShadow ? 0x2000 : 1 (0x240921bf0), x25 = content lensing ? 0x20 : 0 (0x240921bfc); the case is
    ubfx x1, #38, #2 (0x240921c08): 0 text -> x8 + 0x6025e (0x240921c18..0x240921c20), 1 coplanarSidebar ->
    x8 | x25 | 0x6035e (0x240921d3c), 2 mix (not modelled), 3 no-payload -> switch on kind (below)."""
    x8 = 0x2000 if S['ForceDarkShadow'] else 1
    x25 = 0x20 if content_lensing else 0
    top = (u40 >> 38) & 3
    if top == 0:
        return x8 + 0x6025e
    if top == 1:
        return x8 | x25 | 0x6035e
    if top == 2:
        # 0x240921c30..d04 recursively evaluates each owned child configuration;
        # the fractional weight does not affect which layer families are needed.
        def child_layers(child):
            return layers_for(child['kind'], child['flags'], child['b22'] != 0, S,
                              child['u40'], mix=child.get('mix'))
        return child_layers(mix['from']) | child_layers(mix['to'])
    name = RESOLVED_BASE[kind] if kind < len(RESOLVED_BASE) else 'identity'
    if name in ('regular', 'notificationCenter', 'cartouchePopover', 'track', 'tab', 'menu', 'siriSnippet',
                'carplayUltra'):
        return x8 | x25 | 0x6035e                                    # 0x240921d3c
    if name in ('clear', 'controlCenter', 'dock', 'avplayer'):
        return x25 + 0x6031e                                         # 0x240921d6c
    if name == 'identity':
        return ((x8 | x25) + 0x4035e) & MASK64                       # 0x240921d7c
    if name in ('control', 'slider'):
        return x8 | 0x1e031e                                         # 0x240921d48
    if name == 'loupe':
        return x8 | 0x16031c                                         # 0x240921da8
    if name == 'camera':
        return x25 + 0x6030e                                         # 0x240921db4
    if name == 'monogram':
        return 0x24031e                                              # 0x240921d4c
    if name == 'focusBorder':
        return x25 | 0x5c300                                         # 0x240921e78
    if name == 'scrim':
        return 0x20006 if not (env_flags_value & 0x800000) else 0x20206   # 0x240921d90
    if name == 'chiclet':                                            # 0x240921e3c..0x240921e74 (fork D)
        from . import variants_d
        return variants_d.layers_chiclet(env_flags_value, content_lensing, S)
    if name == 'keyboard':                                           # 0x240921dc4..0x240921e38 (fork D)
        from . import variants_d
        return variants_d.layers_keyboard(env_flags_value, content_lensing, S)
    raise NotImplementedError('Layers for %s' % name)


# ---------------------------------------------------------------- ResolvedConfiguration (sub_2409791c0)

def resolved_base(base, subvariant, opt):
    """sub_2409791c0 jump table 0x24086f554 (Configuration.Base no-payload case -> (kind, u40)); forceScrim (options
    bit 5, 0x2409792c8) -> scrim (5). Returns (kind, u40)."""
    NP = 0xc000000000
    if opt & 0x20:
        return 5, NP
    if base == 'focusBorder':
        return 6, NP                                                 # 0x2409793f8
    if base == 'text':
        # payload case (Configuration.Base top bits 0): the Text box {frost: Float?, normalizedFactor: Float?} is copied
        # (0x2409792e4..0x2409792fc): kind word = frost | tag << 32, 40-bit word = normalizedFactor | tag << 32 (top
        # bits 0 = ResolvedConfiguration.Base.text).  AppKit _variant 6 uses the static Configuration.text
        # (initialiser 0x24090f6a8: both nil, tag byte 1 at +0x14 / +0x1c) -> (0x100000000, 0x100000000).
        return 0x100000000, 0x100000000
    if base == 'regular':                                             # 0x2409795f0
        if (opt & 0x40) and subvariant == 0:
            return 17, NP                                            # track (forceSubdued)
        return {9: 18, 0xa: 17, 0x16: 19, 0x19: 20}.get(subvariant, 1), NP   # 0x240979664..
    table = {'clear': 3, 'dock': 9, 'appIcons': 4, 'widgets': 4, 'avplayer': 14, 'facetime': 14, 'controlCenter': 7,
             'notificationCenter': 2, 'monogram': 16, 'bubbles': 1, 'identity': 0, 'keyboard': 8, 'sidebar': 1,
             'control': 10, 'loupe': 11, 'slider': 12, 'camera': 13, 'cartouchePopover': 15, 'menu': 19,
             'siriSnippet': 20, 'carplayUltra': 21}
    if base == 'abuttedSidebar':
        return 0, 0x4000000000                                       # coplanarSidebar(.sidebar) (0x240979648)
    if base == 'inspector':
        return 1, 0x4000000000                                       # coplanarSidebar(.inspector) (0x240979604)
    return table[base], NP


def layers_removed(base, subvariant, copt, content_effect_cfg, S=SOLARIUM_DEFAULTS):
    """sub_2409271e8 (for no-payload Configuration bases): layers removed by the configuration."""
    x23 = ((0x50 if copt & 0x1000 else 0x40) if copt & 0x2000 else (0x10 if copt & 0x1000 else 0))
    w22 = 0x10c220
    x8 = None
    if base == 'regular':
        if subvariant in (0x1b, 0x1c, 0x1d): x8 = 0x50
        elif subvariant == 0x17: x8 = x23 | 0x40
        elif subvariant == 0x18: x8 = x23 | w22 | 0x40
    elif base == 'clear' and subvariant in (0x15, 8) or base == 'widgets':
        x8 = x23 if S.get('EnableHomeScreenExteriorEffects', 0) else 0x50       # sub_24096e698 (not identified: assumed 0)
    elif base == 'dock':
        x8 = x23 if S.get('EnableDockExteriorEffects', 0) else 0x50             # sub_24096e72c
    elif base == 'appIcons':
        x8 = (x23 | 0x600) if S.get('EnableHomeScreenExteriorEffects', 0) else 0x650
    elif base == 'controlCenter' and subvariant == 0x20:
        x8 = 0x4617b
    elif base == 'carplayUltra' and subvariant == 0x1e:
        x8 = x23 | 0x200
    if x8 is None:
        x8 = (x23 | 0x10) if S.get('DisableOuterRefraction', 0) else x23          # sub_24096e7c0
    if copt & 0x10: x8 |= 0x2001                                     # excludeShadow
    if copt & 0x4: x8 |= 0xe245f                                     # excludePlatterEffects
    if copt & 0x8: x8 |= w22 + 0x100                                 # excludeForegroundEffects
    x20 = x8 | ((copt << 1) & 0x180000)
    ce = content_effect_cfg                                          # Configuration.contentEffect (0 auto,1 none,2 clip,3 lense)
    if ce in (2, 3):
        return x20
    if ce != 0:
        return x20 | 0x100 if copt & 0x10000 else x20
    return x20 | 0x100 if (copt & 0x10001) == 0x10000 else x20      # 0x240927444..0x24092745c


def layers_added(base, subvariant):
    """sub_2409219e4 (no-payload bases): clear + subvariant 0x1a/5 -> 0x40, dock -> 1, else 0."""
    if base == 'clear':
        return 0x40 if subvariant in (0x1a, 5) else 0
    if base == 'dock':
        return 1
    return 0


def resolve_configuration(base, subvariant, copt, env, frost=0, interaction=0, opt_level=None, content_effect=0,
                          tints=0, lum_fixed=False, S=SOLARIUM_DEFAULTS):
    """sub_2409791c0 (Configuration -> ResolvedConfiguration) for no-payload Configuration bases.
    content_effect: Configuration.ContentEffect.Storage (0 automatic, 1 none, 2 clip, 3 lense)."""
    opt = resolved_options(copt, base, subvariant)                   # sub_240974e60
    flags = env_flags(opt, env, base, copt, tints=tints, lum_fixed=lum_fixed, S=S)   # sub_2409737f8 (x2 / x27)
    kind, u40 = resolved_base(base, subvariant, opt)
    if kind is None:
        return {'kind': None, 'u40': 0, 'vbyte': subvariant, 'b0e': 0, 'u64_10': opt, 'flags': flags, 'b20': interaction,
                'b21': 0, 'b22': 0, 'layers': 0}
    fr = frost if frost else env.get('frost', 0)                     # config+8, else Environment.frost (0x240979440)
    fr = 1 if fr == 1 else (2 if fr == 2 else 0)
    if content_effect <= 1:                                          # 0x240979490
        ce = ((opt & 1) << 1) if content_effect == 0 else 0
    else:
        ce = 1 if content_effect == 2 else 2
    lay = (layers_for(kind, flags, content_lensing=(ce != 0), S=S, u40=u40) | layers_added(base, subvariant)) & \
        ~layers_removed(base, subvariant, copt, content_effect, S)
    ol = 0 if opt_level is None else opt_level                       # 0x24097957c (nil = 3 -> 0)
    if ((subvariant - 1) & 0xff) < 3 and (opt & 0x40):
        ol = 2                                                       # 0x24097958c..0x240979598
    return {'kind': kind, 'u40': u40, 'vbyte': subvariant, 'b0e': fr, 'u64_10': opt, 'flags': flags,
            'b20': interaction, 'b21': ol, 'b22': ce, 'layers': lay & MASK64}
