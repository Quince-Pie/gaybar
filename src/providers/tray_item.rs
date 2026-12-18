//! Complete current KDE item property adapter. Payload bytes remain borrowed;
//! semantic repairs and source identities are prepared before export.
use super::envelope::{Header, Packet, Span};
use serde::de::{DeserializeSeed, Error, IgnoredAny, MapAccess, SeqAccess, Visitor};
use serde::{Deserialize, Deserializer};
use std::{fmt, marker::PhantomData, slice};
use zbus::wire::{
    DynamicType, Endian, ObjectPath, Signature, Type,
    serialized::{Context, Data},
};

const NAMES: [&str; 16] = [
    "Category",
    "Id",
    "Title",
    "Status",
    "WindowId",
    "IconThemePath",
    "Menu",
    "ItemIsMenu",
    "IconName",
    "IconPixmap",
    "OverlayIconName",
    "OverlayIconPixmap",
    "AttentionIconName",
    "AttentionIconPixmap",
    "AttentionMovieName",
    "ToolTip",
];
const FAMILY_FIELD: [usize; 4] = [9, 11, 13, 15];
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Pixmap {
    pub width: i32,
    pub height: i32,
    pub pixels: Span,
    pub ordinal: u32,
    pub family: u8,
    pub issues: u8,
    pub reserved: u16,
}
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Diagnostic {
    pub key_offset: u32,
    pub element: u32,
    pub property: u8,
    pub issue: u8,
    pub reserved: u16,
}
const _: () = assert!(size_of::<Pixmap>() == 24 && size_of::<Diagnostic>() == 12);
#[repr(C)]
pub struct View {
    pub text: [Span; 13],
    pub source: [u32; 16],
    pub present: u16,
    pub typed: u16,
    pub usable: u16,
    pub issues: u16,
    pub invalidated: u16,
    pub window_id: i32,
    pub category: u8,
    pub status: u8,
    pub item_is_menu: u8,
    pub reserved: u8,
    pub first: [u32; 4],
    pub count: [u32; 4],
    pub images: *mut Pixmap,
    pub image_count: u32,
    pub image_capacity: u32,
    pub diagnostics: *mut Diagnostic,
    pub diagnostic_count: u32,
    pub diagnostic_capacity: u32,
}
impl Default for View {
    fn default() -> Self {
        Self {
            text: [Span::default(); 13],
            source: [0; 16],
            present: 0,
            typed: 0,
            usable: 0,
            issues: 0,
            invalidated: 0,
            window_id: 0,
            category: 0,
            status: 0,
            item_is_menu: 0,
            reserved: 0,
            first: [0; 4],
            count: [0; 4],
            images: std::ptr::null_mut(),
            image_count: 0,
            image_capacity: 0,
            diagnostics: std::ptr::null_mut(),
            diagnostic_count: 0,
            diagnostic_capacity: 0,
        }
    }
}
struct State {
    view: View,
    images: Vec<Pixmap>,
    diagnostics: Vec<Diagnostic>,
    allocation: usize,
    limit: usize,
    failure: i32,
}
fn reserve<T: Copy>(v: &mut Vec<T>, allocation: &mut usize, limit: usize) -> Result<(), i32> {
    if v.len() < v.capacity() {
        return Ok(());
    }
    let desired = v.capacity().max(2).checked_mul(2).ok_or(-75)?;
    let available = limit.saturating_sub(*allocation) / size_of::<T>();
    let capacity = desired.min(available);
    if capacity <= v.capacity() {
        return Err(-28);
    }
    let mut next = Vec::new();
    next.try_reserve_exact(capacity).map_err(|_| -12)?;
    next.extend_from_slice(v);
    *allocation = *allocation - v.capacity() * size_of::<T>() + next.capacity() * size_of::<T>();
    *v = next;
    Ok(())
}
impl State {
    fn diagnostic(&mut self, field: usize, key: u32, element: u32, issue: u8) -> Result<(), i32> {
        reserve(&mut self.diagnostics, &mut self.allocation, self.limit)?;
        self.diagnostics.push(Diagnostic {
            key_offset: key,
            element,
            property: field as u8,
            issue,
            reserved: 0,
        });
        self.view.issues |= 1 << field;
        Ok(())
    }
    fn image(&mut self, image: Pixmap) -> Result<(), i32> {
        reserve(&mut self.images, &mut self.allocation, self.limit)?;
        self.images.push(image);
        Ok(())
    }
    fn duplicate(&mut self, field: usize, key: u32) -> Result<(), i32> {
        self.view.usable &= !(1 << field);
        self.diagnostic(field, key, u32::MAX, 2)?;
        if let Some(family) = FAMILY_FIELD.iter().position(|&f| f == field) {
            let first = self.view.first[family] as usize;
            let count = self.view.count[family] as usize;
            for image in &mut self.images[first..first + count] {
                image.issues |= 4;
            }
        }
        Ok(())
    }
}
fn span(base: &[u8], value: &[u8]) -> Result<Span, i32> {
    let offset = (value.as_ptr() as usize)
        .checked_sub(base.as_ptr() as usize)
        .ok_or(-71)?;
    if offset
        .checked_add(value.len())
        .is_none_or(|n| n > base.len())
    {
        return Err(-71);
    }
    Ok(Span {
        offset: offset.try_into().map_err(|_| -75)?,
        length: value.len().try_into().map_err(|_| -75)?,
    })
}
struct Plain<T>(PhantomData<T>);
impl<T: Type> DynamicType for Plain<T> {
    fn signature(&self) -> Signature {
        T::SIGNATURE.clone()
    }
}
impl<'de, T: Deserialize<'de>> DeserializeSeed<'de> for Plain<T> {
    type Value = T;
    fn deserialize<D: Deserializer<'de>>(self, de: D) -> Result<T, D::Error> {
        T::deserialize(de)
    }
}
struct RawPath<'a>(&'a str);
impl Type for RawPath<'_> {
    const SIGNATURE: &'static Signature = &Signature::ObjectPath;
}
impl<'de> Deserialize<'de> for RawPath<'de> {
    fn deserialize<D: Deserializer<'de>>(de: D) -> Result<Self, D::Error> {
        <&str>::deserialize(de).map(Self)
    }
}
struct Typed<S>(S);
impl<S> DynamicType for Typed<S> {
    fn signature(&self) -> Signature {
        Signature::Variant
    }
}
impl<'de, S: DeserializeSeed<'de> + DynamicType> DeserializeSeed<'de> for Typed<S> {
    type Value = Option<S::Value>;
    fn deserialize<D: Deserializer<'de>>(self, de: D) -> Result<Self::Value, D::Error> {
        de.deserialize_struct("Variant", &["signature", "value"], self)
    }
}
impl<'de, S: DeserializeSeed<'de> + DynamicType> Visitor<'de> for Typed<S> {
    type Value = Option<S::Value>;
    fn expecting(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str("a typed item property")
    }
    fn visit_seq<A: SeqAccess<'de>>(self, mut seq: A) -> Result<Self::Value, A::Error> {
        let signature: Signature = seq
            .next_element()?
            .ok_or_else(|| A::Error::custom("signature"))?;
        let value = if signature == self.0.signature() {
            Some(
                seq.next_element_seed(self.0)?
                    .ok_or_else(|| A::Error::custom("value"))?,
            )
        } else {
            seq.next_element::<IgnoredAny>()?
                .ok_or_else(|| A::Error::custom("value"))?;
            None
        };
        if seq.next_element::<IgnoredAny>()?.is_some() {
            return Err(A::Error::custom("extra variant field"));
        }
        Ok(value)
    }
}
struct Images<'a> {
    state: &'a mut State,
    base: &'a [u8],
    field: usize,
    family: usize,
    key: u32,
}
impl DynamicType for Images<'_> {
    fn signature(&self) -> Signature {
        <Vec<(i32, i32, &serde_bytes::Bytes)>>::SIGNATURE.clone()
    }
}
impl<'de> DeserializeSeed<'de> for Images<'_> {
    type Value = ();
    fn deserialize<D: Deserializer<'de>>(self, de: D) -> Result<(), D::Error> {
        de.deserialize_seq(self)
    }
}
impl<'de> Visitor<'de> for Images<'_> {
    type Value = ();
    fn expecting(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str("item pixmap representations")
    }
    fn visit_seq<A: SeqAccess<'de>>(self, mut seq: A) -> Result<(), A::Error> {
        let mut ordinal = 0u32;
        while let Some((width, height, pixels)) =
            seq.next_element::<(i32, i32, &serde_bytes::Bytes)>()?
        {
            let issues = if width <= 0 || height <= 0 {
                1
            } else if (width as u64) * (height as u64) * 4 != pixels.len() as u64 {
                2
            } else {
                0
            };
            let pixels = span(self.base, pixels).map_err(|_| A::Error::custom("pixel span"))?;
            let image = Pixmap {
                width,
                height,
                pixels,
                ordinal,
                family: self.family as u8,
                issues,
                reserved: 0,
            };
            if let Err(error) = self.state.image(image) {
                self.state.failure = error;
                return Err(A::Error::custom("metadata quota"));
            }
            if issues != 0 {
                if let Err(error) = self.state.diagnostic(
                    self.field,
                    self.key,
                    ordinal,
                    if issues == 1 { 6 } else { 7 },
                ) {
                    self.state.failure = error;
                    return Err(A::Error::custom("diagnostic quota"));
                }
            }
            ordinal = ordinal
                .checked_add(1)
                .ok_or_else(|| A::Error::custom("ordinal"))?;
        }
        Ok(())
    }
}
struct Tooltip<'a> {
    state: &'a mut State,
    base: &'a [u8],
    key: u32,
}
impl DynamicType for Tooltip<'_> {
    fn signature(&self) -> Signature {
        <(&str, Vec<(i32, i32, &serde_bytes::Bytes)>, &str, &str)>::SIGNATURE.clone()
    }
}
impl<'de> DeserializeSeed<'de> for Tooltip<'_> {
    type Value = ();
    fn deserialize<D: Deserializer<'de>>(self, de: D) -> Result<(), D::Error> {
        de.deserialize_tuple(4, self)
    }
}
impl<'de> Visitor<'de> for Tooltip<'_> {
    type Value = ();
    fn expecting(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str("an item tooltip")
    }
    fn visit_seq<A: SeqAccess<'de>>(self, mut seq: A) -> Result<(), A::Error> {
        let icon: &str = seq
            .next_element()?
            .ok_or_else(|| A::Error::custom("tooltip icon"))?;
        let first = self.state.images.len();
        self.state.view.first[3] = first as u32;
        seq.next_element_seed(Images {
            state: self.state,
            base: self.base,
            field: 15,
            family: 3,
            key: self.key,
        })?
        .ok_or_else(|| A::Error::custom("tooltip images"))?;
        self.state.view.count[3] = (self.state.images.len() - first) as u32;
        let title: &str = seq
            .next_element()?
            .ok_or_else(|| A::Error::custom("tooltip title"))?;
        let description: &str = seq
            .next_element()?
            .ok_or_else(|| A::Error::custom("tooltip description"))?;
        self.state.view.text[10] =
            span(self.base, icon.as_bytes()).map_err(|_| A::Error::custom("tooltip span"))?;
        self.state.view.text[11] =
            span(self.base, title.as_bytes()).map_err(|_| A::Error::custom("tooltip span"))?;
        self.state.view.text[12] = span(self.base, description.as_bytes())
            .map_err(|_| A::Error::custom("tooltip span"))?;
        if seq.next_element::<IgnoredAny>()?.is_some() {
            return Err(A::Error::custom("extra tooltip field"));
        }
        Ok(())
    }
}
fn property<'de, A: MapAccess<'de>>(
    map: &mut A,
    state: &mut State,
    base: &[u8],
    field: usize,
    key: u32,
) -> Result<(), A::Error> {
    state.view.present |= 1 << field;
    state.view.source[field] = key;
    let mut typed = true;
    match field {
        0 | 1 | 2 | 3 | 5 | 8 | 10 | 12 | 14 => {
            if let Some(value) = map.next_value_seed(Typed(Plain::<&str>(PhantomData)))? {
                let index = match field {
                    0..=3 => field,
                    5 => 4,
                    8 => 6,
                    10 => 7,
                    12 => 8,
                    14 => 9,
                    _ => unreachable!(),
                };
                state.view.text[index] =
                    span(base, value.as_bytes()).map_err(|_| A::Error::custom("text span"))?;
                let invalid = if field == 0 {
                    state.view.category = match value {
                        "ApplicationStatus" => 1,
                        "Communications" => 2,
                        "SystemServices" => 3,
                        "Hardware" => 4,
                        _ => 0,
                    };
                    if state.view.category == 0 { 3 } else { 0 }
                } else if field == 3 {
                    state.view.status = match value {
                        "Passive" => 1,
                        "Active" => 2,
                        "NeedsAttention" => 3,
                        _ => 0,
                    };
                    if state.view.status == 0 { 4 } else { 0 }
                } else {
                    0
                };
                if invalid != 0 {
                    if let Err(error) = state.diagnostic(field, key, u32::MAX, invalid) {
                        state.failure = error;
                        return Err(A::Error::custom("diagnostic quota"));
                    }
                } else {
                    state.view.usable |= 1 << field;
                }
            } else {
                typed = false;
            }
        }
        4 => {
            if let Some(value) = map.next_value_seed(Typed(Plain::<i32>(PhantomData)))? {
                state.view.window_id = value;
                state.view.usable |= 1 << field;
            } else {
                typed = false;
            }
        }
        6 => {
            if let Some(RawPath(value)) =
                map.next_value_seed(Typed(Plain::<RawPath<'de>>(PhantomData)))?
            {
                state.view.text[5] =
                    span(base, value.as_bytes()).map_err(|_| A::Error::custom("menu span"))?;
                if ObjectPath::try_from(value).is_ok() {
                    state.view.usable |= 1 << field;
                } else if let Err(error) = state.diagnostic(field, key, u32::MAX, 5) {
                    state.failure = error;
                    return Err(A::Error::custom("diagnostic quota"));
                }
            } else {
                typed = false;
            }
        }
        7 => {
            if let Some(value) = map.next_value_seed(Typed(Plain::<bool>(PhantomData)))? {
                state.view.item_is_menu = u8::from(value);
                state.view.usable |= 1 << field;
            } else {
                typed = false;
            }
        }
        9 | 11 | 13 => {
            let family = match field {
                9 => 0,
                11 => 1,
                _ => 2,
            };
            let first = state.images.len();
            state.view.first[family] = first as u32;
            typed = map
                .next_value_seed(Typed(Images {
                    state,
                    base,
                    field,
                    family,
                    key,
                }))?
                .is_some();
            state.view.count[family] = (state.images.len() - first) as u32;
            if typed {
                state.view.usable |= 1 << field;
            }
        }
        15 => {
            typed = map
                .next_value_seed(Typed(Tooltip { state, base, key }))?
                .is_some();
            if typed {
                state.view.usable |= 1 << field;
            }
        }
        _ => unreachable!(),
    }
    if typed {
        state.view.typed |= 1 << field;
    } else if let Err(error) = state.diagnostic(field, key, u32::MAX, 1) {
        state.failure = error;
        return Err(A::Error::custom("diagnostic quota"));
    }
    Ok(())
}
struct Properties<'a> {
    state: &'a mut State,
    base: &'a [u8],
}
impl DynamicType for Properties<'_> {
    fn signature(&self) -> Signature {
        Signature::static_dict(&Signature::Str, &Signature::Variant)
    }
}
impl<'de> DeserializeSeed<'de> for Properties<'_> {
    type Value = ();
    fn deserialize<D: Deserializer<'de>>(self, de: D) -> Result<(), D::Error> {
        de.deserialize_map(self)
    }
}
impl<'de> Visitor<'de> for Properties<'_> {
    type Value = ();
    fn expecting(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str("item properties")
    }
    fn visit_map<A: MapAccess<'de>>(self, mut map: A) -> Result<(), A::Error> {
        while let Some(name) = map.next_key::<&str>()? {
            if let Some(field) = NAMES.iter().position(|&n| n == name) {
                let key = span(self.base, name.as_bytes())
                    .map_err(|_| A::Error::custom("key span"))?
                    .offset;
                if self.state.view.present & (1 << field) != 0 {
                    if let Err(error) = self.state.duplicate(field, key) {
                        self.state.failure = error;
                        return Err(A::Error::custom("diagnostic quota"));
                    }
                    map.next_value::<IgnoredAny>()?;
                } else {
                    property(&mut map, self.state, self.base, field, key)?;
                }
            } else {
                map.next_value::<IgnoredAny>()?;
            }
        }
        Ok(())
    }
}
struct Invalidated<'a> {
    state: &'a mut State,
    base: &'a [u8],
}
impl<'de> DeserializeSeed<'de> for Invalidated<'_> {
    type Value = ();
    fn deserialize<D: Deserializer<'de>>(self, de: D) -> Result<(), D::Error> {
        de.deserialize_seq(self)
    }
}
impl<'de> Visitor<'de> for Invalidated<'_> {
    type Value = ();
    fn expecting(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str("invalidated properties")
    }
    fn visit_seq<A: SeqAccess<'de>>(self, mut seq: A) -> Result<(), A::Error> {
        while let Some(name) = seq.next_element::<&str>()? {
            if let Some(field) = NAMES.iter().position(|&n| n == name) {
                let bit = 1 << field;
                if self.state.view.invalidated & bit == 0 && self.state.view.present & bit != 0 {
                    let key = span(self.base, name.as_bytes())
                        .map_err(|_| A::Error::custom("invalidation span"))?
                        .offset;
                    if let Err(error) = self.state.diagnostic(field, key, u32::MAX, 8) {
                        self.state.failure = error;
                        return Err(A::Error::custom("diagnostic quota"));
                    }
                }
                self.state.view.invalidated |= bit;
                self.state.view.usable &= !bit;
                if let Some(family) = FAMILY_FIELD.iter().position(|&f| f == field) {
                    let first = self.state.view.first[family] as usize;
                    let count = self.state.view.count[family] as usize;
                    for image in &mut self.state.images[first..first + count] {
                        image.issues |= 8;
                    }
                }
            }
        }
        Ok(())
    }
}
struct Changed<'a> {
    state: &'a mut State,
    base: &'a [u8],
}
impl DynamicType for Changed<'_> {
    fn signature(&self) -> Signature {
        <(
            &str,
            std::collections::BTreeMap<&str, zbus::wire::Variant<'_>>,
            Vec<&str>,
        )>::SIGNATURE
            .clone()
    }
}
impl<'de> DeserializeSeed<'de> for Changed<'_> {
    type Value = bool;
    fn deserialize<D: Deserializer<'de>>(self, de: D) -> Result<bool, D::Error> {
        de.deserialize_tuple(3, self)
    }
}
impl<'de> Visitor<'de> for Changed<'_> {
    type Value = bool;
    fn expecting(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str("PropertiesChanged")
    }
    fn visit_seq<A: SeqAccess<'de>>(self, mut seq: A) -> Result<bool, A::Error> {
        let interface: &str = seq
            .next_element()?
            .ok_or_else(|| A::Error::custom("interface"))?;
        let ours = interface == "org.kde.StatusNotifierItem";
        if ours {
            seq.next_element_seed(Properties {
                state: self.state,
                base: self.base,
            })?
            .ok_or_else(|| A::Error::custom("properties"))?;
            seq.next_element_seed(Invalidated {
                state: self.state,
                base: self.base,
            })?
            .ok_or_else(|| A::Error::custom("invalidated"))?;
        } else {
            seq.next_element::<IgnoredAny>()?
                .ok_or_else(|| A::Error::custom("properties"))?;
            seq.next_element::<IgnoredAny>()?
                .ok_or_else(|| A::Error::custom("invalidated"))?;
        }
        if seq.next_element::<IgnoredAny>()?.is_some() {
            return Err(A::Error::custom("extra change field"));
        }
        Ok(ours)
    }
}
// A single property is projected through the same map consumer, preserving one
// semantic implementation for snapshots and Get replies.
struct Single<'a> {
    state: &'a mut State,
    base: &'a [u8],
    field: usize,
}
impl DynamicType for Single<'_> {
    fn signature(&self) -> Signature {
        Signature::Variant
    }
}
struct OneMap<D> {
    de: Option<D>,
}
impl<'de, D: Deserializer<'de>> MapAccess<'de> for OneMap<D> {
    type Error = D::Error;
    fn next_key_seed<K: DeserializeSeed<'de>>(
        &mut self,
        _: K,
    ) -> Result<Option<K::Value>, D::Error> {
        Ok(None)
    }
    fn next_value_seed<V: DeserializeSeed<'de>>(&mut self, seed: V) -> Result<V::Value, D::Error> {
        seed.deserialize(
            self.de
                .take()
                .ok_or_else(|| D::Error::custom("value already consumed"))?,
        )
    }
}
impl<'de> DeserializeSeed<'de> for Single<'_> {
    type Value = ();
    fn deserialize<D: Deserializer<'de>>(self, de: D) -> Result<(), D::Error> {
        let mut map = OneMap { de: Some(de) };
        property(&mut map, self.state, self.base, self.field, 0)
    }
}
fn prepare(
    bytes: &[u8],
    body: usize,
    header: &Header,
    mode: u32,
    field: usize,
    endian: Endian,
    limit: usize,
) -> Result<Option<State>, i32> {
    if limit < size_of::<View>() {
        return Err(-28);
    }
    let expected = match mode {
        0 => "a{sv}",
        1 => "sa{sv}as",
        2 => "v",
        3 => "s",
        _ => return Err(-22),
    };
    if mode == 2 && field >= 16 {
        return Err(-22);
    }
    let offset = header.signature.offset as usize;
    if bytes.get(
        offset
            ..offset
                .checked_add(header.signature.length as usize)
                .ok_or(-71)?,
    ) != Some(expected.as_bytes())
        || body > bytes.len()
    {
        return Err(-71);
    }
    let mut state = State {
        view: View::default(),
        images: Vec::new(),
        diagnostics: Vec::new(),
        allocation: size_of::<View>(),
        limit,
        failure: -71,
    };
    let data = Data::new(&bytes[body..], Context::new(endian, 0));
    let (ours, used) = match mode {
        0 => data
            .deserialize_with_seed(Properties {
                state: &mut state,
                base: bytes,
            })
            .map(|(_, n)| (true, n)),
        1 => data.deserialize_with_seed(Changed {
            state: &mut state,
            base: bytes,
        }),
        2 => data
            .deserialize_with_seed(Single {
                state: &mut state,
                base: bytes,
                field,
            })
            .map(|(_, n)| (true, n)),
        3 => data.deserialize::<&str>().and_then(|(value, n)| {
            state.view.present = 1 << 3;
            state.view.typed = 1 << 3;
            state.view.text[3] =
                span(bytes, value.as_bytes()).map_err(|_| zbus::Error::Failure("span".into()))?;
            state.view.status = match value {
                "Passive" => 1,
                "Active" => 2,
                "NeedsAttention" => 3,
                _ => 0,
            };
            if state.view.status != 0 {
                state.view.usable = 1 << 3;
            } else if let Err(error) = state.diagnostic(3, 0, u32::MAX, 4) {
                state.failure = error;
                return Err(zbus::Error::Failure("diagnostic quota".into()));
            }
            Ok((true, n))
        }),
        _ => unreachable!(),
    }
    .map_err(|_| state.failure)?;
    if used != bytes.len() - body {
        return Err(-71);
    }
    if !ours {
        return Ok(None);
    }
    Ok(Some(state))
}
/// # Safety
/// packet/header are one live transport loan. out is initialized and owns no
/// metadata. Every referenced input extent remains readable throughout this call.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn gb_tray_item_read(
    packet: *const Packet,
    header: *const Header,
    mode: u32,
    field: u8,
    limit: u32,
    out: *mut View,
) -> i32 {
    if packet.is_null() || header.is_null() || out.is_null() {
        return -22;
    }
    let p = unsafe { &*packet };
    let out = unsafe { &mut *out };
    if p.bytes.data.is_null()
        || !out.images.is_null()
        || !out.diagnostics.is_null()
        || out.image_capacity != 0
        || out.diagnostic_capacity != 0
        || out.image_count != 0
        || out.diagnostic_count != 0
    {
        return -22;
    }
    let bytes = unsafe { slice::from_raw_parts(p.bytes.data, p.bytes.length as usize) };
    let endian = if p.big_endian {
        Endian::Big
    } else {
        Endian::Little
    };
    match prepare(
        bytes,
        p.body_offset as usize,
        unsafe { &*header },
        mode,
        field as usize,
        endian,
        limit as usize,
    ) {
        Ok(Some(mut state)) => {
            if state.images.capacity() != 0 {
                let (p, n, c) = state.images.into_raw_parts();
                state.view.images = p;
                state.view.image_count = n as u32;
                state.view.image_capacity = c as u32;
            }
            if state.diagnostics.capacity() != 0 {
                let (p, n, c) = state.diagnostics.into_raw_parts();
                state.view.diagnostics = p;
                state.view.diagnostic_count = n as u32;
                state.view.diagnostic_capacity = c as u32;
            }
            *out = state.view;
            0
        }
        Ok(None) => 1,
        Err(error) => error,
    }
}
/// # Safety
/// view solely owns the unchanged metadata descriptors returned above. Borrowed
/// packet bytes are not freed. Every other copy of these pointers is invalidated.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn gb_tray_item_release(view: *mut View) {
    if let Some(v) = unsafe { view.as_mut() } {
        if !v.images.is_null() {
            drop(unsafe {
                Vec::from_raw_parts(v.images, v.image_count as usize, v.image_capacity as usize)
            });
        }
        if !v.diagnostics.is_null() {
            drop(unsafe {
                Vec::from_raw_parts(
                    v.diagnostics,
                    v.diagnostic_count as usize,
                    v.diagnostic_capacity as usize,
                )
            });
        }
        *v = View::default();
    }
}
