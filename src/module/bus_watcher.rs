//! Prepared RegisteredStatusNotifierItems changes; other properties are skipped
//! without materializing a generic variant graph.
use super::{ArraySeed, Span, View, span};
use serde::Deserializer;
use serde::de::{DeserializeSeed, Error, IgnoredAny, MapAccess, SeqAccess, Visitor};
use std::{cell::Cell, collections::BTreeMap, fmt};
use zbus::wire::{DynamicType, Signature, Type, Variant, serialized::Data};

const NAME: &str = "RegisteredStatusNotifierItems";
struct ListVariant<'a>(ArraySeed<'a>);
impl<'de> DeserializeSeed<'de> for ListVariant<'_> {
    type Value = Option<Vec<Span>>;
    fn deserialize<D: Deserializer<'de>>(self, de: D) -> Result<Self::Value, D::Error> {
        de.deserialize_struct("Variant", &["signature", "value"], self)
    }
}
impl<'de> Visitor<'de> for ListVariant<'_> {
    type Value = Option<Vec<Span>>;
    fn expecting(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str("item-list variant")
    }
    fn visit_seq<A: SeqAccess<'de>>(self, mut seq: A) -> Result<Self::Value, A::Error> {
        let signature: Signature = seq
            .next_element()?
            .ok_or_else(|| A::Error::custom("signature"))?;
        let value = if &signature == <Vec<&str>>::SIGNATURE {
            Some(
                seq.next_element_seed(self.0)?
                    .ok_or_else(|| A::Error::custom("list"))?,
            )
        } else {
            seq.next_element::<IgnoredAny>()?
                .ok_or_else(|| A::Error::custom("value"))?;
            None
        };
        if seq.next_element::<IgnoredAny>()?.is_some() {
            return Err(A::Error::custom("variant fields"));
        }
        Ok(value)
    }
}
struct Properties<'a> {
    base: &'a [u8],
    limit: usize,
    failure: &'a Cell<i32>,
    out: &'a mut View,
    array: &'a mut Vec<Span>,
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
        f.write_str("watcher properties")
    }
    fn visit_map<A: MapAccess<'de>>(self, mut map: A) -> Result<(), A::Error> {
        while let Some(name) = map.next_key::<&str>()? {
            if name != NAME {
                map.next_value::<IgnoredAny>()?;
                continue;
            }
            if self.out.number & 1 != 0 {
                self.out.number = (self.out.number | 8) & !2;
                map.next_value::<IgnoredAny>()?;
                continue;
            }
            self.out.number |= 1;
            match map.next_value_seed(ListVariant(ArraySeed {
                base: self.base,
                limit: self.limit,
                failure: self.failure,
                variant: false,
            }))? {
                Some(array) => {
                    self.out.number |= 2;
                    *self.array = array;
                }
                None => self.out.number |= 16,
            }
        }
        Ok(())
    }
}
struct Invalidated<'a>(&'a mut View);
impl<'de> DeserializeSeed<'de> for Invalidated<'_> {
    type Value = ();
    fn deserialize<D: Deserializer<'de>>(self, de: D) -> Result<(), D::Error> {
        de.deserialize_seq(self)
    }
}
impl<'de> Visitor<'de> for Invalidated<'_> {
    type Value = ();
    fn expecting(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str("invalidated names")
    }
    fn visit_seq<A: SeqAccess<'de>>(self, mut seq: A) -> Result<(), A::Error> {
        while let Some(name) = seq.next_element::<&str>()? {
            if name == NAME {
                self.0.number = (self.0.number | 4) & !2;
            }
        }
        Ok(())
    }
}
struct Changed<'a>(Properties<'a>);
impl DynamicType for Changed<'_> {
    fn signature(&self) -> Signature {
        <(&str, BTreeMap<&str, Variant<'_>>, Vec<&str>)>::SIGNATURE.clone()
    }
}
impl<'de> DeserializeSeed<'de> for Changed<'_> {
    type Value = ();
    fn deserialize<D: Deserializer<'de>>(self, de: D) -> Result<(), D::Error> {
        de.deserialize_tuple(3, self)
    }
}
impl<'de> Visitor<'de> for Changed<'_> {
    type Value = ();
    fn expecting(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str("watcher PropertiesChanged")
    }
    fn visit_seq<A: SeqAccess<'de>>(self, mut seq: A) -> Result<(), A::Error> {
        let interface: &str = seq
            .next_element()?
            .ok_or_else(|| A::Error::custom("interface"))?;
        self.0.out.texts[0] =
            span(self.0.base, interface).map_err(|_| A::Error::custom("interface span"))?;
        if interface == "org.kde.StatusNotifierWatcher" {
            let out = &mut *self.0.out;
            seq.next_element_seed(Properties { out, ..self.0 })?
                .ok_or_else(|| A::Error::custom("properties"))?;
            seq.next_element_seed(Invalidated(out))?
                .ok_or_else(|| A::Error::custom("invalidated"))?;
        } else {
            seq.next_element::<IgnoredAny>()?
                .ok_or_else(|| A::Error::custom("properties"))?;
            seq.next_element::<IgnoredAny>()?
                .ok_or_else(|| A::Error::custom("invalidated"))?;
        }
        if seq.next_element::<IgnoredAny>()?.is_some() {
            return Err(A::Error::custom("change fields"));
        }
        Ok(())
    }
}
pub(super) fn read(
    bytes: &[u8],
    data: &Data<'_, '_>,
    length: usize,
    limit: usize,
    out: &mut View,
    array: &mut Vec<Span>,
) -> Result<(), i32> {
    let failure = Cell::new(-71);
    let (_, used) = data
        .deserialize_with_seed(Changed(Properties {
            base: bytes,
            limit,
            failure: &failure,
            out,
            array,
        }))
        .map_err(|_| failure.get())?;
    if used != length {
        return Err(-71);
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde::{Serialize, Serializer, ser::SerializeMap};
    use zbus::wire::{Endian, as_variant::Serialize as V, serialized::Context};
    struct Fields<'a>(&'a [bool]);
    impl Type for Fields<'_> {
        const SIGNATURE: &'static Signature = <BTreeMap<&str, Variant<'_>>>::SIGNATURE;
    }
    impl Serialize for Fields<'_> {
        fn serialize<S: Serializer>(&self, serializer: S) -> Result<S::Ok, S::Error> {
            let mut map = serializer.serialize_map(Some(self.0.len()))?;
            for &typed in self.0 {
                if typed {
                    let list = &[":1.1/A", ":1.2/B"][..];
                    map.serialize_entry(NAME, &V(&list))?;
                } else {
                    map.serialize_entry(NAME, &V(&42u32))?;
                }
            }
            map.end()
        }
    }
    #[test]
    fn semantic_flags_and_invalidation() {
        for endian in [Endian::Little, Endian::Big] {
            for (entries, invalid, expected) in [
                (&[true][..], false, 3),
                (&[false][..], false, 17),
                (&[true, true][..], false, 9),
                (&[false, true][..], false, 25),
                (&[true][..], true, 5),
                (&[][..], true, 4),
            ] {
                let names = if invalid { vec![NAME, NAME] } else { vec![] };
                let body = (
                    "org.kde.StatusNotifierWatcher",
                    Fields(entries),
                    names.as_slice(),
                );
                let data = zbus::wire::to_bytes(Context::new(endian, 0), &body).unwrap();
                let mut view = View::default();
                let mut array = Vec::new();
                read(
                    data.bytes(),
                    &data,
                    data.bytes().len(),
                    128,
                    &mut view,
                    &mut array,
                )
                .unwrap();
                assert_eq!(view.number, expected);
                assert_eq!(
                    array.len(),
                    if entries.first() == Some(&true) { 2 } else { 0 }
                );
            }
        }
    }
}
