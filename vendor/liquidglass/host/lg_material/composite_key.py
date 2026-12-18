"""ResolvedComposite.Key hash/equality; literal DesignLibrary field order.

Non-boxed raw49-byte keys and recursive semantic Mix nodes are supported.
Box addresses are never substituted for the contents hashed by Apple.
"""
from dataclasses import dataclass
import struct
from .swift_hash import Hasher

PLAIN_CASES=(0,1,2,3,5,6,7,8,10,11,12,13,14,15,16,17,18,19,20,21,22,23)
FIELDS=('kind','u40','vbyte','b0e','u64_10','flags','b20','b21','b22','layers')

def _optional_float(h,bits):
    absent=(bits>>32)&255==1
    h.combine(not absent,1)
    if not absent:
        value=bits&0xffffffff
        h.combine(0 if value&0x7fffffff==0 else value,4)

@dataclass(frozen=True,slots=True,eq=False)
class ResolvedKey:
    raw:bytes
    mix:tuple|None=None  # from ResolvedKey(configuration only),to,fraction

    def __post_init__(self):
        if len(self.raw)!=49:raise ValueError('ResolvedComposite.Key has49 meaningful bytes')
        if (self.raw[12]>>6==2)!=(self.mix is not None):raise ValueError('boxed Mix needs its explicit recursive contents')

    @classmethod
    def from_identity(cls,key):
        identity,scheme=key;cfg=dict(zip(FIELDS,identity,strict=True));raw=bytearray(49)
        struct.pack_into('<Q',raw,0,cfg['kind']);raw[8:13]=int(cfg['u40']).to_bytes(5,'little')
        raw[13]=cfg['vbyte'];raw[14]=cfg['b0e']
        struct.pack_into('<2Q',raw,16,cfg['u64_10'],cfg['flags'])
        raw[32:35]=bytes((cfg['b20'],cfg['b21'],cfg['b22']))
        struct.pack_into('<Q',raw,40,cfg['layers']);raw[48]=scheme
        return cls(bytes(raw))

    def _configuration_hash(self,h):
        b=self.raw;kind=struct.unpack_from('<Q',b)[0];u40=int.from_bytes(b[8:13],'little');family=u40>>38
        if family==0:
            h.combine(4);_optional_float(h,kind);_optional_float(h,u40)
        elif family==1:h.combine(9);h.combine(kind&255)
        elif family==2:
            h.combine(24)
            left,right,fraction=self.mix
            left._configuration_hash(h);right._configuration_hash(h)
            h.combine(0 if fraction==0 else struct.unpack('<Q',struct.pack('<d',fraction))[0])
        else:h.combine(PLAIN_CASES[kind] if kind<=21 else 0)
        for off,width in ((13,1),(14,1),(16,8),(24,8),(32,1),(33,1),(34,1),(40,8)):
            h.combine(int.from_bytes(b[off:off+width],'little'))

    def hash(self,process_seed,table_seed=0):
        h=Hasher.create(process_seed,table_seed);self._configuration_hash(h);h.combine(self.raw[48]);return h.finalize()

    def _configuration_equal(self,other):
        a,b=self.raw,other.raw;fa,fb=a[12]>>6,b[12]>>6
        if fa!=fb:return False
        if fa==0:
            for offset in (0,8):
                absent_a=a[offset+4]==1;absent_b=b[offset+4]==1
                if absent_a!=absent_b:return False
                if not absent_a and struct.unpack_from('<f',a,offset)[0]!=struct.unpack_from('<f',b,offset)[0]:return False
        elif fa==1:
            if a[0]!=b[0]:return False
        elif fa==2:
            left,right,fraction=self.mix;ol,orr,of=other.mix
            if not left._configuration_equal(ol) or not right._configuration_equal(orr) or fraction!=of:return False
        elif a[:8]!=b[:8]:return False
        return all(a[o:o+w]==b[o:o+w] for o,w in ((13,2),(16,16),(32,3),(40,8)))

    def __eq__(self,other):
        return isinstance(other,ResolvedKey) and self.raw[48]==other.raw[48] and self._configuration_equal(other)

    def __iter__(self):
        b=self.raw
        identity=(struct.unpack_from('<Q',b)[0],int.from_bytes(b[8:13],'little'),b[13],b[14],
                  struct.unpack_from('<Q',b,16)[0],struct.unpack_from('<Q',b,24)[0],b[32],b[33],b[34],
                  struct.unpack_from('<Q',b,40)[0])
        yield identity
        yield b[48]
