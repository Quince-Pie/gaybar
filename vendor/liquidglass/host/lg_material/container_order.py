"""Actual AppKit registered-view ordering, grouping and64-bit tint tags.

`identity` is GlassIdentity's semantic field tuple: identifier, configuration,
backdrop-context identity, color scheme, contrast and adaptive appearance.
Its configuration is the pre-tint DesignLibrary configuration produced by the
existing view-input front end. Tints and geometry are not hash-set keys.
"""
from dataclasses import dataclass
from .swift_table import NativeSet
from .swift_unicode import nfc


def view_identity(inputs, *, backdrop_context=None):
    """Produce GlassIdentity from the supported NSGlassEffectView properties.

    The backdrop context is the application's opaque object identity. Its
    state is shared by all views using that identity; it must not be replaced
    by a captured group number. Appearance and accessibility inputs represent
    the effective environment at this layout, as in the material front end.
    """
    from . import inputs as I
    from .material_model import config_base
    base = config_base(inputs)
    adaptive = inputs.get('adaptive', 0)
    if adaptive not in (0, 1, 2):
        raise ValueError('AppKit adaptive appearance has three cases')
    options = I.CONFIG_DEFAULT_OPTIONS.get(base, 0)
    if adaptive != 1: options |= 0x4000
    if inputs.get('lensing') == 2: options |= 1
    if inputs.get('reducedShadow'): options |= 0x800000
    if inputs.get('subdued') == 1: options |= 0x40
    if inputs.get('scrim') == 1: options |= 0x20
    if inputs.get('clips'): options |= 0x10
    interaction = {None: 0, 0: 0, 1: 3, 2: 2}[inputs.get('interaction')]
    optimization = inputs.get('optLevel')
    if optimization not in (0, 1, 2): optimization = None
    #184e1852c builds the pre-tint Configuration. All remaining fields are
    #the base's static defaults or are shared through backdrop_context.
    configuration = (base, I.subvariant_index(inputs.get('subvariant')),
                     options, interaction, optimization)
    identifier = inputs.get('group')
    if identifier is not None:
        #184e225f8 /184e36688 use Swift String canonical equality.
        identifier = nfc(identifier)
    return (identifier, configuration, backdrop_context,
            int(inputs.get('appearance', 'light') == 'dark'),
            int(bool(inputs.get('ic', False))), int(adaptive == 1))

@dataclass(frozen=True,slots=True)
class View:
    object_id:int
    identity:tuple
    z_order:int
    tint:object=None
    hidden:bool=False
    disabled_embedding:int=0
    geometry:tuple=()

@dataclass(frozen=True,slots=True)
class Group:
    level:int
    identity:tuple
    views:tuple[View,...]
    tags:tuple[int,...]

def tag_views(views):
    counter=1;out=[]
    for view in views:
        if view.tint is not None:counter=(counter<<1)&0xffffffffffffffff;out.append(counter)
        else:out.append(1)
    return tuple(out)

def groups(registration:NativeSet,views:dict[int,View],*,automatically_splits=True):
    #184e22efc visibility filtering is a native Set.filter: a partial result
    #gets a fresh table/seed, while the all-kept result preserves bucket order.
    filtered=registration.filtered(lambda ident:not views[ident].hidden and views[ident].disabled_embedding==0)
    ordered=[views[ident] for ident in filtered.ordered()]
    if not ordered:return ()
    first=ordered[0].identity
    if not automatically_splits or all(view.identity==first for view in ordered[1:]):
        return (Group(0,first,tuple(ordered),tag_views(ordered)),)
    #184e27f68 uses Swift's stable sort with _NSViewGetZOrder ascending;
    #184e24124 is ChunkedBySequence.Iterator.next, comparing GlassIdentity.
    ordered.sort(key=lambda view:view.z_order)
    chunks=[];current=[]
    for view in ordered:
        if current and current[-1].identity!=view.identity:
            chunks.append(tuple(current));current=[]
        current.append(view)
    chunks.append(tuple(current))
    return tuple(Group(i,chunk[0].identity,chunk,tag_views(chunk)) for i,chunk in enumerate(chunks))

def z_orders(children:dict[int,tuple[int,...]],root:int):
    #_NSViewGetZOrder184ad47bc uses preorder starting1. Descendant counts
    #include the view itself. Both cached20-bit quantities trap at0xfffff.
    order={};stack=[root];number=1
    while stack:
        view=stack.pop()
        if view in order:raise ValueError('NSView hierarchy must be acyclic and singly parented')
        if number>=0xfffff:raise OverflowError('native NSView z-order20-bit bound')
        order[view]=number;number+=1;stack.extend(reversed(children.get(view,())))
    return order


def layout_views(registration, properties, geometry, children, root, *,
                 backdrop_contexts=None, hidden_nodes=(), disabled_embedding=None,
                 automatically_splits=True):
    """Produce groups/tags from registration history and unsorted view inputs.

    `children` preserves application subview order and includes non-glass views.
    Hidden ancestors participate in AppKit's visibility predicate. Registration
    and deregistration mutate `registration` through its insert/remove methods.
    """
    order = z_orders(children, root)
    hidden = set(hidden_nodes)
    hidden.update(ident for ident, value in properties.items() if value.get('hidden'))
    stack = [(root, False)]
    while stack:
        ident, inherited = stack.pop()
        inherited = inherited or ident in hidden
        if inherited: hidden.add(ident)
        stack.extend((child, inherited) for child in children.get(ident, ()))
    contexts, disabled = backdrop_contexts or {}, disabled_embedding or {}
    states = {}
    for ident in registration.ordered():
        value = properties[ident]
        tint = None if value.get('tint') is None and value.get('tintLinear') is None else True
        states[ident] = View(ident, view_identity(value, backdrop_context=contexts.get(ident)),
                             order[ident], tint, ident in hidden, disabled.get(ident, 0), tuple(geometry[ident]))
    return groups(registration, states, automatically_splits=automatically_splits)


def group_inputs(group, properties, *, spacing, size):
    """Project a produced group into MaterialProvider's existing raw-input API."""
    inputs = dict(properties[group.views[0].object_id])
    for name in ('container', 'tints', 'tint', 'tintLinear'):
        inputs.pop(name, None)
    inputs['container'] = dict(size=tuple(size), spacing=spacing,
                               views=[view.geometry for view in group.views], tags=group.tags)
    inputs['tints'] = []
    for view, tag in zip(group.views, group.tags, strict=True):
        if view.tint is None: continue
        raw = properties[view.object_id]
        tint = {'tags': tag, 'tint': raw.get('tint'), 'tintLinear': raw.get('tintLinear')}
        if 'tintHeadroom' in raw: tint['headroom'] = raw['tintHeadroom']
        inputs['tints'].append(tint)
    return inputs
