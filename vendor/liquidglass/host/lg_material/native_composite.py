"""ResolvedComposite with extracted native Dictionary order."""
from dataclasses import dataclass
import numpy as np
from .swift_dictionary import NativeDictionary

@dataclass(slots=True,eq=False)
class NativeComposite:
    dictionary:NativeDictionary
    luminance:float=0.0

    @property
    def weights(self):return self.dictionary

    def empty(self):
        d=self.dictionary
        return NativeComposite(NativeDictionary(d.process_seed,d.allocate_seed,d.deterministic),np.float32(0.))

    def __eq__(self,other):
        return isinstance(other,NativeComposite) and self.dictionary==other.dictionary and self.luminance==other.luminance

    def scaled(self,factor):
        return NativeComposite(self.dictionary.scaled(factor),np.float32(0.) if factor==0 else np.float32(self.luminance*np.float32(factor)))

    def added(self,other):
        return NativeComposite(self.dictionary.combined(other.dictionary),np.float32(self.luminance+other.luminance))

    def subtracted(self,other):
        return NativeComposite(self.dictionary.combined(other.dictionary,subtract=True),np.float32(self.luminance-other.luminance))

    def magnitude_squared(self):
        norm=float(np.float32(self.luminance*self.luminance))
        for value in self.dictionary.values():norm=norm+value*value
        return norm
