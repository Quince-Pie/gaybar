"""Provider adapter with native hash order and explicit runtime entropy.

The source's process entropy and allocation identities are runtime inputs.
Deterministic mode is Apple's supported SWIFT_DETERMINISTIC_HASHING branch:
per-table seeds derive from scale and require no allocator identities.
"""
from dataclasses import dataclass
from collections.abc import Callable
from .material_provider import MaterialProvider
from .resolved_value import ColorVector
from .color_animation import hdr_encode,hdr_decode
from .swift_hash import hash_word
from .swift_dictionary import NativeDictionary
from .composite_key import ResolvedKey
from .native_composite import NativeComposite

@dataclass(frozen=True,slots=True)
class UIntKey:
    value:int
    def hash(self,process_seed,table_seed=0):return hash_word(self.value,process_seed,table_seed)

@dataclass(slots=True,eq=False)
class NativeTintValue:
    dictionary:NativeDictionary

    @property
    def colors(self):return self.dictionary

    def empty(self):
        d=self.dictionary
        return NativeTintValue(NativeDictionary(d.process_seed,d.allocate_seed,d.deterministic))

    def __eq__(self,other):return isinstance(other,NativeTintValue) and self.dictionary==other.dictionary

    def decode(self):
        out=[]
        for key,value in sorted(self.dictionary.items(),key=lambda pair:pair[0].value):
            rgba,headroom=hdr_decode(value.values);out.append({'tags':key.value,'color':rgba,'headroom':headroom})
        return out

    def scaled(self,factor):return NativeTintValue(self.dictionary.map_values(lambda value:value.scaled(factor)))

    def _combined(self,other,subtract):
        d=self.dictionary.copy()
        for key,value in other.dictionary.items():
            previous=d.get(key)
            if previous is None:
                value=ColorVector().combined(value,subtract=True) if subtract else value
            else:value=previous.combined(value,subtract=subtract)
            d.set(key,value)
        return NativeTintValue(d)

    def added(self,other):return self._combined(other,False)
    def subtracted(self,other):return self._combined(other,True)

    def magnitude_squared(self):
        value=0.0
        for color in self.dictionary.values():value=value+color.magnitude_squared()
        return value

@dataclass(frozen=True,slots=True)
class HashEnvironment:
    process_seed:tuple[int,int]
    allocate_seed:Callable[[str,int],int]|None=None
    deterministic:bool=False

    def __post_init__(self):
        if len(self.process_seed)!=2 or any(not isinstance(x,int) or not 0<=x<1<<64 for x in self.process_seed):
            raise ValueError('process_seed must contain two UInt64 values')
        if not self.deterministic and self.allocate_seed is None:
            raise ValueError('randomized native ordering requires a runtime allocation-identity provider')

    def dictionary(self):
        return NativeDictionary(self.process_seed,self.allocate_seed or (lambda reason,scale:0),self.deterministic)

    def registration(self):
        from .swift_table import NativeSet
        return NativeSet(self.process_seed,self.allocate_seed or (lambda reason,scale:0),self.deterministic)

@dataclass(slots=True,kw_only=True)
class OrderedMaterialProvider(MaterialProvider):
    hash_environment:HashEnvironment

    def _make_composite(self,identity,scheme,luminance):
        dictionary=self.hash_environment.dictionary().from_items([(ResolvedKey.from_identity((identity,scheme)),1.0)])
        return NativeComposite(dictionary,luminance)

    def _make_tints(self,tints):
        #24092e4d0 initializes empty; reserveCapacity(tints.count)24092e4fc;
        #then input-array order assignment, including repeated-tag replacement.
        entries=[(UIntKey(t['tags']),ColorVector(hdr_encode(t['color'],t.get('headroom',float('nan'))))) for t in tints]
        return NativeTintValue(self.hash_environment.dictionary().from_items(entries,unique=False))
