use super::envelope::{Header, Packet, Span};
use serde::de::{DeserializeSeed, Error, IgnoredAny, SeqAccess, Visitor};
use serde::{Deserialize, Deserializer};
use std::{cell::Cell, fmt, slice};
use zbus::wire::{
    DynamicType, Endian, Signature, Type,
    as_variant::Deserialize as V,
    serialized::{Context, Data},
};
#[path = "bus_watcher.rs"]
mod watcher;

#[repr(C)]
pub struct View {
    pub texts: [Span; 3],
    pub number: u32,
    pub array: *mut Span,
    pub count: u32,
    pub capacity: u32,
}
impl Default for View {
    fn default() -> Self {
        Self {
            texts: [Span::default(); 3],
            number: 0,
            array: std::ptr::null_mut(),
            count: 0,
            capacity: 0,
        }
    }
}
fn span(base: &[u8], s: &str) -> Result<Span, i32> {
    let offset = (s.as_ptr() as usize)
        .checked_sub(base.as_ptr() as usize)
        .ok_or(-71)?;
    if offset.checked_add(s.len()).is_none_or(|n| n > base.len()) {
        return Err(-71);
    }
    Ok(Span {
        offset: offset.try_into().map_err(|_| -75)?,
        length: s.len().try_into().map_err(|_| -75)?,
    })
}
struct ArraySeed<'a> {
    base: &'a [u8],
    limit: usize,
    failure: &'a Cell<i32>,
    variant: bool,
}
impl DynamicType for ArraySeed<'_> {
    fn signature(&self) -> Signature {
        if self.variant {
            Signature::Variant
        } else {
            <Vec<&str>>::SIGNATURE.clone()
        }
    }
}
impl<'de> DeserializeSeed<'de> for ArraySeed<'_> {
    type Value = Vec<Span>;
    fn deserialize<D: Deserializer<'de>>(self, de: D) -> Result<Self::Value, D::Error> {
        if self.variant {
            de.deserialize_struct("Variant", &["signature", "value"], self)
        } else {
            de.deserialize_seq(self)
        }
    }
}
impl<'de> Visitor<'de> for ArraySeed<'_> {
    type Value = Vec<Span>;
    fn expecting(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str("a string array")
    }
    fn visit_seq<A: SeqAccess<'de>>(self, mut seq: A) -> Result<Self::Value, A::Error> {
        if self.variant {
            let signature: Signature = seq
                .next_element()?
                .ok_or_else(|| A::Error::custom("signature"))?;
            if &signature != <Vec<&str>>::SIGNATURE {
                return Err(A::Error::custom("array type"));
            }
            let inner = ArraySeed {
                variant: false,
                ..self
            };
            let result = seq
                .next_element_seed(inner)?
                .ok_or_else(|| A::Error::custom("array"))?;
            if seq.next_element::<IgnoredAny>()?.is_some() {
                return Err(A::Error::custom("extra variant field"));
            }
            return Ok(result);
        }
        let mut result = Vec::<Span>::new();
        while let Some(value) = seq.next_element::<&str>()? {
            if result.len() == result.capacity() {
                let wanted = result
                    .capacity()
                    .max(4)
                    .checked_mul(2)
                    .ok_or_else(|| A::Error::custom("capacity"))?;
                let available = (self.limit / size_of::<Span>()).saturating_sub(result.capacity());
                let next = wanted.min(available);
                if next <= result.capacity() {
                    self.failure.set(-28);
                    return Err(A::Error::custom("metadata quota"));
                }
                let mut grown = Vec::new();
                if grown.try_reserve_exact(next).is_err() {
                    self.failure.set(-12);
                    return Err(A::Error::custom("metadata allocation"));
                }
                grown.extend_from_slice(&result);
                result = grown;
            }
            result.push(span(self.base, value).map_err(|_| A::Error::custom("span"))?);
        }
        Ok(result)
    }
}
fn value<'a, T: Deserialize<'a> + Type>(data: &'a Data<'_, '_>, length: usize) -> Result<T, i32> {
    let (value, used) = data.deserialize::<T>().map_err(|_| -71)?;
    if used != length {
        return Err(-71);
    }
    Ok(value)
}
struct IgnoredVariant;
impl Type for IgnoredVariant {
    const SIGNATURE: &'static Signature = &Signature::Variant;
}
impl<'de> Deserialize<'de> for IgnoredVariant {
    fn deserialize<D: Deserializer<'de>>(de: D) -> Result<Self, D::Error> {
        IgnoredAny::deserialize(de).map(|_| Self)
    }
}
fn prepare(
    bytes: &[u8],
    body: usize,
    header: &Header,
    kind: u32,
    endian: Endian,
    allocation: usize,
) -> Result<(View, Vec<Span>), i32> {
    let signatures = [
        "", "s", "ss", "sss", "u", "i", "b", "su", "as", "v", "v", "v",
    ];
    let expected = if kind == 13 {
        "sa{sv}as"
    } else if kind == 16 {
        "ssv"
    } else {
        signatures.get(kind as usize).ok_or(-22)?
    };
    let start = header.signature.offset as usize;
    let end = start
        .checked_add(header.signature.length as usize)
        .ok_or(-71)?;
    if bytes.get(start..end) != Some(expected.as_bytes()) || body > bytes.len() {
        return Err(-71);
    }
    let payload = &bytes[body..];
    let data = Data::new(payload, Context::new(endian, 0));
    let length = payload.len();
    let mut out = View::default();
    let mut array = Vec::new();
    match kind {
        0 => {
            value::<()>(&data, length)?;
        }
        1 => out.texts[0] = span(bytes, value::<&str>(&data, length)?)?,
        2 => {
            let (a, b) = value::<(&str, &str)>(&data, length)?;
            out.texts[0] = span(bytes, a)?;
            out.texts[1] = span(bytes, b)?;
        }
        3 => {
            let (a, b, c) = value::<(&str, &str, &str)>(&data, length)?;
            out.texts = [span(bytes, a)?, span(bytes, b)?, span(bytes, c)?];
        }
        4 => out.number = value::<u32>(&data, length)?,
        5 => out.number = value::<i32>(&data, length)? as u32,
        6 => out.number = u32::from(value::<bool>(&data, length)?),
        7 => {
            let (a, n) = value::<(&str, u32)>(&data, length)?;
            out.texts[0] = span(bytes, a)?;
            out.number = n;
        }
        8 | 9 => {
            let failure = Cell::new(-71);
            let seed = ArraySeed {
                base: bytes,
                limit: allocation,
                failure: &failure,
                variant: kind == 9,
            };
            let (spans, used) = data
                .deserialize_with_seed(seed)
                .map_err(|_| failure.get())?;
            if used != length {
                return Err(-71);
            }
            array = spans;
        }
        10 => out.number = value::<V<i32>>(&data, length)?.0 as u32,
        11 => out.number = u32::from(value::<V<bool>>(&data, length)?.0),
        13 => watcher::read(bytes, &data, length, allocation, &mut out, &mut array)?,
        16 => {
            let (a, b, _) = value::<(&str, &str, IgnoredVariant)>(&data, length)?;
            out.texts[0] = span(bytes, a)?;
            out.texts[1] = span(bytes, b)?;
        }
        _ => return Err(-22),
    }
    Ok((out, array))
}
/// # Safety
/// packet/header describe the same current transport loan; out is initialized
/// and owns no array. Every referenced packet extent remains readable here.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn gb_bus_body_read(
    packet: *const Packet,
    header: *const Header,
    kind: u32,
    allocation: u32,
    out: *mut View,
) -> i32 {
    if packet.is_null() || header.is_null() || out.is_null() {
        return -22;
    }
    let packet = unsafe { &*packet };
    let out = unsafe { &mut *out };
    if packet.bytes.data.is_null() || !out.array.is_null() || out.capacity != 0 || out.count != 0 {
        return -22;
    }
    let bytes = unsafe { slice::from_raw_parts(packet.bytes.data, packet.bytes.length as usize) };
    let endian = if packet.big_endian {
        Endian::Big
    } else {
        Endian::Little
    };
    match prepare(
        bytes,
        packet.body_offset as usize,
        unsafe { &*header },
        kind,
        endian,
        allocation as usize,
    ) {
        Ok((mut view, spans)) => {
            if spans.capacity() != 0 {
                let Ok(capacity) = u32::try_from(spans.capacity()) else {
                    return -75;
                };
                let (array, count, _) = spans.into_raw_parts();
                view.array = array;
                view.count = count as u32;
                view.capacity = capacity;
            }
            *out = view;
            0
        }
        Err(error) => error,
    }
}
/// # Safety
/// view is initialized and has sole ownership of the unchanged array descriptor
/// returned by gb_bus_body_read. Borrowed packet bytes are never freed here.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn gb_bus_body_release(view: *mut View) {
    if let Some(view) = unsafe { view.as_mut() } {
        if !view.array.is_null() {
            drop(unsafe {
                Vec::from_raw_parts(view.array, view.count as usize, view.capacity as usize)
            });
        }
        *view = View::default();
    }
}
