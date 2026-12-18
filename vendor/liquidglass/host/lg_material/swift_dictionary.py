"""Swift Dictionary storage order for extracted material arithmetic.

Source uses the same load factor/probing as NativeSet, separate key/value
storage, a preserved seed for copies and an allocation identity for rehashes.
The key protocol supplies Apple's hash and equality, including NaN semantics.
"""
from dataclasses import dataclass,field
from collections.abc import Callable
from .swift_table import scale_for_capacity

@dataclass(slots=True,eq=False)
class NativeDictionary:
    process_seed:tuple[int,int]
    allocate_seed:Callable[[str,int],int]
    deterministic:bool=False
    scale:int=0
    seed:int=0
    slots:list=field(default_factory=lambda:[None])
    count:int=0

    @property
    def capacity(self):return int(float(1<<self.scale)*0.75)

    def items(self):return (entry for entry in self.slots if entry is not None)
    def values(self):return (entry[1] for entry in self.slots if entry is not None)
    def __len__(self):return self.count

    def __eq__(self,other):
        if self is other:return True
        if not isinstance(other,NativeDictionary) or self.count!=other.count:return False
        missing=object()
        for key,value in self.items():
            candidate=other.get(key,missing)
            if candidate is missing or value!=candidate:return False
        return True

    def _bucket(self,key):
        mask=len(self.slots)-1;index=key.hash(self.process_seed,self.seed)&mask
        while self.slots[index] is not None and not (self.slots[index][0]==key):index=(index+1)&mask
        return index

    def get(self,key,default=None):
        entry=self.slots[self._bucket(key)]
        return default if entry is None else entry[1]

    def _allocate(self,count,reason):
        self.scale=scale_for_capacity(count);identity=self.allocate_seed(reason,self.scale)
        self.seed=self.scale if self.deterministic else identity
        self.slots=[None]*(1<<self.scale);self.count=0

    def copy(self):
        return NativeDictionary(self.process_seed,self.allocate_seed,self.deterministic,self.scale,self.seed,self.slots.copy(),self.count)

    def set(self,key,value):
        index=self._bucket(key)
        if self.slots[index] is not None:
            self.slots[index]=(self.slots[index][0],value);return
        if self.count>=self.capacity:
            old=list(self.items());self._allocate(self.count+1,'grow')
            for k,v in old:self.slots[self._bucket(k)]=(k,v);self.count+=1
            index=self._bucket(key)
        self.slots[index]=(key,value);self.count+=1

    def from_items(self,items,*,unique=True):
        items=tuple(items)
        out=NativeDictionary(self.process_seed,self.allocate_seed,self.deterministic)
        if not items:return out
        out._allocate(len(items),'initialize')
        for key,value in items:
            if unique and out.slots[out._bucket(key)] is not None:raise ValueError('native unique-keys constructor precondition')
            out.set(key,value)
        return out

    def map_values(self,function):
        out=self.copy();out.slots=[None if entry is None else (entry[0],function(entry[1])) for entry in out.slots]
        return out

    def filtered(self,predicate):
        kept=[entry for entry in self.items() if predicate(*entry)]
        out=NativeDictionary(self.process_seed,self.allocate_seed,self.deterministic)
        if not kept:return out
        if len(kept)==self.count:return self.copy()
        out._allocate(len(kept),'filter')
        for k,v in kept:out.slots[out._bucket(k)]=(k,v);out.count+=1
        return out

    def combined(self,other,*,subtract=False):
        out=self.copy()
        for key,value in other.items():
            index=out._bucket(key);entry=out.slots[index]
            out.set(key,(-value if subtract else value) if entry is None else (entry[1]-value if subtract else entry[1]+value))
        return out.filtered(lambda key,value:not abs(value)<2.0**-26)

    def scaled(self,factor):
        if factor==0:return NativeDictionary(self.process_seed,self.allocate_seed,self.deterministic)
        return self.map_values(lambda value:value*factor).filtered(lambda key,value:not abs(value)<2.0**-26)
