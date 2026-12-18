"""Native Swift linear-probing Set order from the supplied Apple instructions.

Allocator identity is intentionally supplied. Apple hashes that identity into
table order (or uses scale when deterministic hashing is enabled). Copying
preserves the seed and slots; growing/filtering rehashes old bucket order.
"""
from dataclasses import dataclass,field
from collections.abc import Callable
import math

from .swift_hash import hash_word

def scale_for_capacity(capacity:int)->int:
    # Swift193c775c0: max(capacity,1), UCVTF/FDIV/FRINTP, max(c+1,...),CLZ.
    c=max(capacity,1)
    rounded=math.ceil(float(c)/0.75)
    if rounded>=1<<63 or c>=((1<<63)-1):raise OverflowError('Swift Set capacity conversion traps')
    return (max(c+1,rounded)-1).bit_length()

@dataclass(slots=True)
class NativeSet:
    process_seed:tuple[int,int]
    allocate_seed:Callable[[str,int],int]
    deterministic:bool=False
    scale:int=0
    seed:int=0
    slots:list[int|None]=field(default_factory=lambda:[None])
    count:int=0

    @property
    def capacity(self):return int(float(1<<self.scale)*0.75)

    def ordered(self):return [item for item in self.slots if item is not None]

    def _bucket(self,item):
        mask=len(self.slots)-1
        index=hash_word(item,self.process_seed,self.seed)&mask
        while self.slots[index] is not None and self.slots[index]!=item:index=(index+1)&mask
        return index

    def copy(self):
        return NativeSet(self.process_seed,self.allocate_seed,self.deterministic,self.scale,self.seed,self.slots.copy(),self.count)

    def _allocate(self,count,reason):
        self.scale=scale_for_capacity(count)
        identity=self.allocate_seed(reason,self.scale)
        self.seed=self.scale if self.deterministic else identity
        self.slots=[None]*(1<<self.scale);self.count=0

    def insert(self,item:int)->bool:
        index=self._bucket(item)
        if self.slots[index] is not None:return False
        if self.count>=self.capacity:
            old=self.ordered();self._allocate(self.count+1,'grow')
            for entry in old:
                self.slots[self._bucket(entry)]=entry;self.count+=1
            index=self._bucket(item)
        self.slots[index]=item;self.count+=1;return True

    def remove(self,item:int)->bool:
        hole=self._bucket(item)
        if self.slots[hole] is None:return False
        mask=len(self.slots)-1;cursor=(hole+1)&mask
        # AppKit184f5bdf0: move a following element when the hole lies in its
        # wrapped cluster interval. No tombstones and no capacity shrink.
        while self.slots[cursor] is not None:
            entry=self.slots[cursor]
            ideal=hash_word(entry,self.process_seed,self.seed)&mask
            if ((cursor-ideal)&mask)>=((cursor-hole)&mask):
                self.slots[hole]=entry;hole=cursor
            cursor=(cursor+1)&mask
        self.slots[hole]=None;self.count-=1;return True

    def filtered(self,predicate):
        retained=[item for item in self.ordered() if predicate(item)]
        result=NativeSet(self.process_seed,self.allocate_seed,self.deterministic)
        if not retained:return result
        if len(retained)==self.count:return self.copy()
        result._allocate(len(retained),'filter')
        for entry in retained:
            result.slots[result._bucket(entry)]=entry;result.count+=1
        return result

    def description(self):
        return {'count':self.count,'capacity':self.capacity,'scale':self.scale,'seed':hex(self.seed),
                'rows':[[i,hex(item)] for i,item in enumerate(self.slots) if item is not None]}
