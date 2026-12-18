"""Apple Swift Hasher transcription, supplied macOS26.6.1 libswiftCore.

Source: init19409f940, combine193ea7364/73ec/7494/753c,
finalize193c5e2ec and193da4d84. The two process entropy words are explicit
inputs; per-table seed is XORed into word0. No Python hash enters this model.
"""
from dataclasses import dataclass
import struct

MASK=(1<<64)-1

def _rotate(value,amount):
    return ((value<<amount)|(value>>(64-amount)))&MASK

def _round(v):
    a,b,c,d=v
    a=(a+b)&MASK;b=_rotate(b,13)^a;a=_rotate(a,32)
    c=(c+d)&MASK;d=_rotate(d,16)^c
    a=(a+d)&MASK;d=_rotate(d,21)^a
    c=(c+b)&MASK;b=_rotate(b,17)^c;c=_rotate(c,32)
    return [a,b,c,d]

@dataclass(slots=True)
class Hasher:
    state:list[int]
    count:int=0
    tail:bytes=b''

    @classmethod
    def create(cls,process_seed:tuple[int,int],table_seed:int=0):
        a,b=process_seed;a^=table_seed&MASK
        return cls([a^0x736f6d6570736575,b^0x646f72616e646f6d,
                    a^0x6c7967656e657261,b^0x7465646279746573])

    def combine(self,word:int,width:int=8):
        if width not in (1,2,4,8):raise ValueError('native fixed-width combine expects1,2,4,8bytes')
        value=(word&((1<<(width*8))-1)).to_bytes(width,'little')
        pending=self.tail+value
        self.count=(self.count+width)&255
        if len(pending)>=8:
            message=int.from_bytes(pending[:8],'little')
            self.state[3]^=message
            self.state=_round(self.state)
            self.state[0]^=message
            pending=pending[8:]
        self.tail=pending

    def packed(self):
        tail=int.from_bytes(self.tail,'little')|(self.count<<56)
        return struct.pack('<9Q',tail,*self.state,0,0,0,0)

    def finalize(self):
        message=int.from_bytes(self.tail,'little')|(self.count<<56)
        v=self.state.copy();v[3]^=message;v=_round(v);v[0]^=message;v[2]^=255
        for _ in range(3):v=_round(v)
        return v[0]^v[1]^v[2]^v[3]

def hash_word(word:int,process_seed:tuple[int,int],table_seed:int=0):
    h=Hasher.create(process_seed,table_seed);h.combine(word);return h.finalize()
