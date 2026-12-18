//! Prepared, borrowed header view for an already framed module-side packet.
//! Full body interpretation and exact service/item/menu ownership remain with
//! the dispatcher. The transport's packet loan owns all exported byte spans.
use serde::de::{Error, IgnoredAny, SeqAccess, Visitor};
use serde::{Deserialize, Deserializer};
use std::{fmt, slice};
use zbus::wire::{
    Endian, Signature, Type, Variant,
    serialized::{Context, Data},
};

#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Span {
    pub offset: u32,
    pub length: u32,
}
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Header {
    pub path: Span,
    pub interface: Span,
    pub member: Span,
    pub error: Span,
    pub destination: Span,
    pub sender: Span,
    pub signature: Span,
    pub reply: u32,
    pub present: u16,
    pub reserved: u16,
}
const _: () = assert!(size_of::<Header>() == 64);

#[derive(Clone, Copy)]
enum Field<'a> {
    String(&'a str),
    Path(&'a str),
    Signature(&'a str),
    Word(u32),
    Other,
}
struct FieldVisitor;
impl<'de> Visitor<'de> for FieldVisitor {
    type Value = Field<'de>;
    fn expecting(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str("a header variant")
    }
    fn visit_seq<A: SeqAccess<'de>>(self, mut seq: A) -> Result<Self::Value, A::Error> {
        let sig: Signature = seq
            .next_element()?
            .ok_or_else(|| A::Error::custom("signature"))?;
        let field = match sig {
            Signature::Str => Field::String(
                seq.next_element()?
                    .ok_or_else(|| A::Error::custom("string"))?,
            ),
            Signature::ObjectPath => {
                let value: &str = seq
                    .next_element()?
                    .ok_or_else(|| A::Error::custom("path"))?;
                zbus::wire::ObjectPath::try_from(value).map_err(A::Error::custom)?;
                Field::Path(value)
            }
            Signature::Signature => {
                let value: &str = seq
                    .next_element()?
                    .ok_or_else(|| A::Error::custom("signature value"))?;
                Signature::try_from(value).map_err(A::Error::custom)?;
                Field::Signature(value)
            }
            Signature::U32 => Field::Word(
                seq.next_element()?
                    .ok_or_else(|| A::Error::custom("word"))?,
            ),
            _ => {
                seq.next_element::<IgnoredAny>()?
                    .ok_or_else(|| A::Error::custom("extension"))?;
                Field::Other
            }
        };
        if seq.next_element::<IgnoredAny>()?.is_some() {
            return Err(A::Error::custom("extra variant field"));
        }
        Ok(field)
    }
}
impl<'de> Deserialize<'de> for Field<'de> {
    fn deserialize<D: Deserializer<'de>>(de: D) -> Result<Self, D::Error> {
        de.deserialize_any(FieldVisitor)
    }
}
#[derive(Default)]
struct Fields<'a> {
    values: [Option<Field<'a>>; 9],
    present: u16,
}
impl Type for Fields<'_> {
    const SIGNATURE: &'static Signature = <Vec<(u8, Variant<'static>)>>::SIGNATURE;
}
struct FieldsVisitor;
impl<'de> Visitor<'de> for FieldsVisitor {
    type Value = Fields<'de>;
    fn expecting(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str("the complete header field array")
    }
    fn visit_seq<A: SeqAccess<'de>>(self, mut seq: A) -> Result<Self::Value, A::Error> {
        let mut fields = Fields::default();
        let mut seen = [0u64; 4];
        while let Some((code, field)) = seq.next_element::<(u8, Field<'de>)>()? {
            let (word, bit) = (code as usize / 64, 1u64 << (code % 64));
            if code == 0 || seen[word] & bit != 0 {
                return Err(A::Error::custom("header field identity"));
            }
            seen[word] |= bit;
            if code <= 9 {
                fields.values[code as usize - 1] = Some(field);
                fields.present |= 1 << code;
            }
        }
        Ok(fields)
    }
}
impl<'de> Deserialize<'de> for Fields<'de> {
    fn deserialize<D: Deserializer<'de>>(de: D) -> Result<Self, D::Error> {
        de.deserialize_seq(FieldsVisitor)
    }
}
fn span(bytes: &[u8], value: &str) -> Result<Span, ()> {
    let offset = (value.as_ptr() as usize)
        .checked_sub(bytes.as_ptr() as usize)
        .ok_or(())?;
    if offset.checked_add(value.len()).ok_or(())? > bytes.len() {
        return Err(());
    }
    Ok(Span {
        offset: offset.try_into().map_err(|_| ())?,
        length: value.len().try_into().map_err(|_| ())?,
    })
}

/// Extends an existing framing invariant. The caller supplies the exact original
/// field extent, aligned body boundary, kind and byte order from that framing.
pub fn prepare(
    bytes: &[u8],
    fields_end: usize,
    body: usize,
    kind: u8,
    endian: Endian,
) -> Result<Header, ()> {
    if fields_end < 16 || fields_end > body || body > bytes.len() || body % 8 != 0 {
        return Err(());
    }
    let data = Data::new(&bytes[12..fields_end], Context::new(endian, 12));
    let (fields, used): (Fields<'_>, _) = data.deserialize().map_err(|_| ())?;
    if used != fields_end - 12 {
        return Err(());
    }
    let mut out = Header {
        present: fields.present,
        ..Header::default()
    };
    for (index, field) in fields.values.into_iter().enumerate() {
        let Some(field) = field else { continue };
        let code = index + 1;
        match (code, field) {
            (1, Field::Path(v)) => {
                out.path = span(bytes, v)?;
            }
            (2, Field::String(v)) => {
                zbus::names::InterfaceName::try_from(v).map_err(|_| ())?;
                out.interface = span(bytes, v)?;
            }
            (3, Field::String(v)) => {
                zbus::names::MemberName::try_from(v).map_err(|_| ())?;
                out.member = span(bytes, v)?;
            }
            (4, Field::String(v)) => {
                zbus::names::ErrorName::try_from(v).map_err(|_| ())?;
                out.error = span(bytes, v)?;
            }
            (5, Field::Word(v)) if v != 0 => out.reply = v,
            (6, Field::String(v)) => {
                zbus::names::BusName::try_from(v).map_err(|_| ())?;
                out.destination = span(bytes, v)?;
            }
            (7, Field::String(v)) => {
                zbus::names::BusName::try_from(v).map_err(|_| ())?;
                out.sender = span(bytes, v)?;
            }
            (8, Field::Signature(v)) => {
                out.signature = span(bytes, v)?;
            }
            (9, Field::Word(0)) => (),
            _ => return Err(()),
        }
    }
    let required = match kind {
        1 => (1 << 1) | (1 << 3),
        2 => 1 << 5,
        3 => (1 << 4) | (1 << 5),
        4 => (1 << 1) | (1 << 2) | (1 << 3),
        0 => return Err(()),
        _ => 0,
    };
    if out.present & required != required || (bytes.len() != body && out.signature.length == 0) {
        return Err(());
    }
    Ok(out)
}

#[repr(C)]
pub struct Bytes {
    pub data: *const u8,
    pub length: u32,
}
#[repr(C)]
pub struct Packet {
    pub bytes: Bytes,
    pub generation: u64,
    pub serial: u32,
    pub fields_end: u32,
    pub body_offset: u32,
    pub kind: u8,
    pub flags: u8,
    pub big_endian: bool,
}
/// # Safety
/// packet and out point to their live C objects; packet owns a current transport
/// loan. The readable bytes and framing metadata come from that same loan.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn gb_bus_wire_header(packet: *const Packet, out: *mut Header) -> i32 {
    if packet.is_null() || out.is_null() {
        return -22;
    }
    let packet = unsafe { &*packet };
    if packet.bytes.data.is_null() {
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
        packet.fields_end as usize,
        packet.body_offset as usize,
        packet.kind,
        endian,
    ) {
        Ok(header) => {
            unsafe {
                *out = header;
            }
            0
        }
        Err(()) => -71,
    }
}
