//! Typed messages for the module-side bus/watcher. One output allocation is
//! transferred to C; header/array metadata is borrowed while serializing.
use serde::ser::{Error as _, SerializeMap, SerializeSeq};
use serde::{Serialize, Serializer};
use std::io::{self, Cursor, Seek, SeekFrom, Write};
use std::{slice, str};
use zbus::wire::{
    self, Endian, ObjectPath, Signature, Type, Variant, as_variant::Serialize as V,
    serialized::Context,
};

#[repr(C)]
#[derive(Clone, Copy)]
pub struct Bytes {
    pub data: *const u8,
    pub length: u32,
}
#[repr(C)]
#[derive(Clone, Copy)]
pub struct StringArray {
    pub data: *const Bytes,
    pub count: u32,
    pub host: u32,
}
#[repr(C)]
#[derive(Clone, Copy)]
pub struct StringNumber {
    pub text: Bytes,
    pub number: u32,
}
#[repr(C)]
#[derive(Clone, Copy)]
pub struct NumberString {
    pub number: i32,
    pub text: Bytes,
}
#[repr(C)]
#[derive(Clone, Copy)]
pub struct MenuLayoutArgs {
    pub parent_id: i32,
    pub recursion_depth: i32,
    pub properties: StringArray,
}
#[repr(C)]
#[derive(Clone, Copy)]
pub struct MenuGroupArgs {
    pub ids: *const i32,
    pub id_count: u32,
    pub properties: StringArray,
}
#[repr(C)]
#[derive(Clone, Copy)]
pub struct MenuEvent {
    pub id: i32,
    pub event_id: Bytes,
    pub data_text: Bytes,
    pub data_i32: i32,
    pub timestamp: u32,
    pub data_is_i32: u8,
}
#[repr(C)]
#[derive(Clone, Copy)]
pub struct MenuEvents {
    pub events: *const MenuEvent,
    pub count: u32,
}
#[repr(C)]
#[derive(Clone, Copy)]
pub union Payload {
    pub texts: [Bytes; 3],
    pub number: u32,
    pub su: StringNumber,
    pub numbers: [i32; 2],
    pub int_string: NumberString,
    pub strings: StringArray,
    pub menu_layout: MenuLayoutArgs,
    pub menu_group: MenuGroupArgs,
    pub menu_event: MenuEvent,
    pub menu_events: MenuEvents,
}
#[repr(C)]
pub struct Body {
    pub kind: u32,
    pub value: Payload,
}
#[repr(C)]
pub struct Spec {
    pub path: Bytes,
    pub interface: Bytes,
    pub member: Bytes,
    pub error: Bytes,
    pub destination: Bytes,
    pub serial: u32,
    pub reply: u32,
    pub kind: u8,
    pub flags: u8,
    pub big_endian: bool,
}
#[repr(C)]
pub struct Message {
    pub data: *mut u8,
    pub length: u32,
    pub capacity: u32,
}

unsafe fn text<'a>(bytes: Bytes) -> Result<&'a str, i32> {
    if bytes.length == 0 {
        return Ok("");
    }
    if bytes.data.is_null() {
        return Err(-22);
    }
    let bytes = unsafe { slice::from_raw_parts(bytes.data, bytes.length as usize) };
    if bytes.contains(&0) {
        return Err(-22);
    }
    str::from_utf8(bytes).map_err(|_| -84)
}
struct Names<'a> {
    path: Option<ObjectPath<'a>>,
    interface: &'a str,
    member: &'a str,
    error: &'a str,
    destination: &'a str,
}
unsafe fn names(spec: &Spec) -> Result<Names<'_>, i32> {
    let path = unsafe { text(spec.path)? };
    let names = Names {
        path: if path.is_empty() {
            None
        } else {
            Some(ObjectPath::try_from(path).map_err(|_| -22)?)
        },
        interface: unsafe { text(spec.interface)? },
        member: unsafe { text(spec.member)? },
        error: unsafe { text(spec.error)? },
        destination: unsafe { text(spec.destination)? },
    };
    if spec.serial == 0 || !(1..=4).contains(&spec.kind) || spec.flags & !7 != 0 {
        return Err(-22);
    }
    if !names.interface.is_empty() {
        zbus::names::InterfaceName::try_from(names.interface).map_err(|_| -22)?;
    }
    if !names.member.is_empty() {
        zbus::names::MemberName::try_from(names.member).map_err(|_| -22)?;
    }
    if !names.error.is_empty() {
        zbus::names::ErrorName::try_from(names.error).map_err(|_| -22)?;
    }
    if !names.destination.is_empty() {
        zbus::names::BusName::try_from(names.destination).map_err(|_| -22)?;
    }
    if (spec.kind == 1
        && (names.path.is_none() || names.member.is_empty() || names.destination.is_empty()))
        || ((spec.kind == 2 || spec.kind == 3) && (spec.reply == 0 || names.destination.is_empty()))
        || (spec.kind == 3 && names.error.is_empty())
        || (spec.kind == 4
            && (names.path.is_none() || names.interface.is_empty() || names.member.is_empty()))
    {
        return Err(-22);
    }
    Ok(names)
}
struct RawSignature<'a>(&'a str);
impl Type for RawSignature<'_> {
    const SIGNATURE: &'static Signature = &Signature::Signature;
}
impl Serialize for RawSignature<'_> {
    fn serialize<S: Serializer>(&self, s: S) -> Result<S::Ok, S::Error> {
        s.serialize_str(self.0)
    }
}
struct Fields<'a> {
    names: &'a Names<'a>,
    reply: u32,
    signature: &'a str,
}
impl Type for Fields<'_> {
    const SIGNATURE: &'static Signature = <Vec<(u8, Variant<'static>)>>::SIGNATURE;
}
impl Serialize for Fields<'_> {
    fn serialize<S: Serializer>(&self, s: S) -> Result<S::Ok, S::Error> {
        let n = self.names;
        let mut seq = s.serialize_seq(None)?;
        if let Some(path) = &n.path {
            seq.serialize_element(&(1u8, V(path)))?;
        }
        if !n.interface.is_empty() {
            seq.serialize_element(&(2u8, V(&n.interface)))?;
        }
        if !n.member.is_empty() {
            seq.serialize_element(&(3u8, V(&n.member)))?;
        }
        if !n.error.is_empty() {
            seq.serialize_element(&(4u8, V(&n.error)))?;
        }
        if self.reply != 0 {
            seq.serialize_element(&(5u8, V(&self.reply)))?;
        }
        if !n.destination.is_empty() {
            seq.serialize_element(&(6u8, V(&n.destination)))?;
        }
        if !self.signature.is_empty() {
            seq.serialize_element(&(8u8, V(&RawSignature(self.signature))))?;
        }
        seq.end()
    }
}
struct Strings<'a>(&'a [Bytes]);
impl Type for Strings<'_> {
    const SIGNATURE: &'static Signature = <Vec<&str>>::SIGNATURE;
}
impl Serialize for Strings<'_> {
    fn serialize<S: Serializer>(&self, s: S) -> Result<S::Ok, S::Error> {
        let mut seq = s.serialize_seq(Some(self.0.len()))?;
        for value in self.0 {
            let value = unsafe { text(*value) }.map_err(|_| S::Error::custom("invalid string"))?;
            seq.serialize_element(value)?;
        }
        seq.end()
    }
}
struct MenuEventItem<'a>(&'a MenuEvent);
impl Type for MenuEventItem<'_> {
    const SIGNATURE: &'static Signature = <(i32, &str, Variant<'static>, u32)>::SIGNATURE;
}
impl Serialize for MenuEventItem<'_> {
    fn serialize<S: Serializer>(&self, s: S) -> Result<S::Ok, S::Error> {
        let ev = unsafe { text(self.0.event_id) }.map_err(|_| S::Error::custom("event_id"))?;
        if self.0.data_is_i32 > 1 {
            return Err(S::Error::custom("data_is_i32"));
        }
        if self.0.data_is_i32 != 0 {
            (self.0.id, ev, V(&self.0.data_i32), self.0.timestamp).serialize(s)
        } else {
            let txt = unsafe { text(self.0.data_text) }.map_err(|_| S::Error::custom("data"))?;
            (self.0.id, ev, V(&txt), self.0.timestamp).serialize(s)
        }
    }
}
struct MenuEventList<'a>(&'a [MenuEvent]);
impl Type for MenuEventList<'_> {
    const SIGNATURE: &'static Signature = <Vec<(i32, &str, Variant<'static>, u32)>>::SIGNATURE;
}
impl Serialize for MenuEventList<'_> {
    fn serialize<S: Serializer>(&self, s: S) -> Result<S::Ok, S::Error> {
        let mut seq = s.serialize_seq(Some(self.0.len()))?;
        for item in self.0 {
            seq.serialize_element(&MenuEventItem(item))?;
        }
        seq.end()
    }
}
struct Watcher<'a> {
    items: Strings<'a>,
    host: bool,
    include_version: bool,
}
struct HostChange(bool);
impl Type for HostChange {
    const SIGNATURE: &'static Signature =
        &Signature::static_dict(&Signature::Str, &Signature::Variant);
}
impl Serialize for HostChange {
    fn serialize<S: Serializer>(&self, s: S) -> Result<S::Ok, S::Error> {
        let mut map = s.serialize_map(Some(1))?;
        map.serialize_entry("IsStatusNotifierHostRegistered", &V(&self.0))?;
        map.end()
    }
}
impl Type for Watcher<'_> {
    const SIGNATURE: &'static Signature =
        &Signature::static_dict(&Signature::Str, &Signature::Variant);
}
impl Serialize for Watcher<'_> {
    fn serialize<S: Serializer>(&self, s: S) -> Result<S::Ok, S::Error> {
        let mut map = s.serialize_map(Some(if self.include_version { 3 } else { 2 }))?;
        map.serialize_entry("RegisteredStatusNotifierItems", &V(&self.items))?;
        map.serialize_entry("IsStatusNotifierHostRegistered", &V(&self.host))?;
        if self.include_version {
            map.serialize_entry("ProtocolVersion", &V(&0i32))?;
        }
        map.end()
    }
}
struct Limited {
    cursor: Cursor<Vec<u8>>,
    maximum: u64,
    exceeded: bool,
}
impl Write for Limited {
    fn write(&mut self, bytes: &[u8]) -> io::Result<usize> {
        if self
            .cursor
            .position()
            .checked_add(bytes.len() as u64)
            .is_none_or(|n| n > self.maximum)
        {
            self.exceeded = true;
            return Err(io::Error::from(io::ErrorKind::FileTooLarge));
        }
        self.cursor.write(bytes)
    }
    fn flush(&mut self) -> io::Result<()> {
        Ok(())
    }
}
impl Seek for Limited {
    fn seek(&mut self, from: SeekFrom) -> io::Result<u64> {
        let old = self.cursor.position();
        let next = self.cursor.seek(from)?;
        if next > self.maximum {
            self.cursor.set_position(old);
            self.exceeded = true;
            return Err(io::Error::from(io::ErrorKind::FileTooLarge));
        }
        Ok(next)
    }
}
fn encode<T: Serialize + Type>(
    spec: &Spec,
    names: &Names<'_>,
    signature: &str,
    body: &T,
    maximum: u32,
) -> Result<Vec<u8>, i32> {
    let endian = if spec.big_endian {
        Endian::Big
    } else {
        Endian::Little
    };
    let order = if spec.big_endian { b'B' } else { b'l' };
    let context = Context::new(endian, 0);
    let fields = Fields {
        names,
        reply: spec.reply,
        signature,
    };
    let header = (order, spec.kind, spec.flags, 1u8, 0u32, spec.serial, fields);
    let mut writer = Limited {
        cursor: Cursor::new(Vec::new()),
        maximum: u64::from(maximum.min(1 << 27)),
        exceeded: false,
    };
    unsafe { wire::to_writer(&mut writer, context, &header) }
        .map_err(|_| if writer.exceeded { -90 } else { -22 })?;
    let padding = ((8 - writer.cursor.position() % 8) % 8) as usize;
    writer.write_all(&[0u8; 8][..padding]).map_err(|_| -90)?;
    let start = writer.cursor.position() as usize;
    unsafe { wire::to_writer(&mut writer, context, body) }
        .map_err(|_| if writer.exceeded { -90 } else { -22 })?;
    let mut bytes = writer.cursor.into_inner();
    let body_bytes = (bytes.len() - start) as u32;
    bytes[4..8].copy_from_slice(&if spec.big_endian {
        body_bytes.to_be_bytes()
    } else {
        body_bytes.to_le_bytes()
    });
    Ok(bytes)
}
unsafe fn encoded(spec: &Spec, body: &Body, maximum: u32) -> Result<Vec<u8>, i32> {
    let names = unsafe { names(spec)? };
    match body.kind {
        0 => encode(spec, &names, "", &(), maximum),
        1 => encode(
            spec,
            &names,
            "s",
            &unsafe { text(body.value.texts[0])? },
            maximum,
        ),
        2 => encode(
            spec,
            &names,
            "ss",
            &(unsafe { text(body.value.texts[0])? }, unsafe {
                text(body.value.texts[1])?
            }),
            maximum,
        ),
        3 => encode(
            spec,
            &names,
            "sss",
            &(
                unsafe { text(body.value.texts[0])? },
                unsafe { text(body.value.texts[1])? },
                unsafe { text(body.value.texts[2])? },
            ),
            maximum,
        ),
        4 => encode(spec, &names, "u", &unsafe { body.value.number }, maximum),
        5 => encode(
            spec,
            &names,
            "i",
            &(unsafe { body.value.number } as i32),
            maximum,
        ),
        6 | 11 => {
            let word = unsafe { body.value.number };
            if word > 1 {
                return Err(-22);
            }
            if body.kind == 6 {
                encode(spec, &names, "b", &(word != 0), maximum)
            } else {
                encode(spec, &names, "v", &V(&(word != 0)), maximum)
            }
        }
        7 => {
            let value = unsafe { body.value.su };
            encode(
                spec,
                &names,
                "su",
                &(unsafe { text(value.text)? }, value.number),
                maximum,
            )
        }
        10 => encode(
            spec,
            &names,
            "v",
            &V(&(unsafe { body.value.number } as i32)),
            maximum,
        ),
        8 | 9 | 12 | 13 => {
            let value = unsafe { body.value.strings };
            let bytes = if value.count == 0 {
                &[]
            } else {
                if value.data.is_null() {
                    return Err(-22);
                }
                unsafe { slice::from_raw_parts(value.data, value.count as usize) }
            };
            let strings = Strings(bytes);
            match body.kind {
                8 => encode(spec, &names, "as", &strings, maximum),
                9 => encode(spec, &names, "v", &V(&strings), maximum),
                _ => {
                    if value.host > 1 {
                        return Err(-22);
                    }
                    let watcher = Watcher {
                        items: strings,
                        host: value.host != 0,
                        include_version: body.kind == 12,
                    };
                    if body.kind == 12 {
                        encode(spec, &names, "a{sv}", &watcher, maximum)
                    } else {
                        encode(
                            spec,
                            &names,
                            "sa{sv}as",
                            &("org.kde.StatusNotifierWatcher", watcher, Vec::<&str>::new()),
                            maximum,
                        )
                    }
                }
            }
        }
        14 => encode(
            spec,
            &names,
            "sa{sv}as",
            &(
                "org.kde.StatusNotifierWatcher",
                std::collections::BTreeMap::<&str, Variant<'_>>::new(),
                &["RegisteredStatusNotifierItems"][..],
            ),
            maximum,
        ),
        15 => encode(
            spec,
            &names,
            "a{sv}",
            &std::collections::BTreeMap::<&str, Variant<'_>>::new(),
            maximum,
        ),
        18 => {
            let args = unsafe { body.value.int_string };
            encode(
                spec,
                &names,
                "is",
                &(args.number, unsafe { text(args.text)? }),
                maximum,
            )
        }
        19 => {
            let xy = unsafe { body.value.numbers };
            encode(spec, &names, "ii", &(xy[0], xy[1]), maximum)
        }
        17 => {
            let value = unsafe { body.value.number };
            if value > 1 {
                return Err(-22);
            }
            encode(
                spec,
                &names,
                "sa{sv}as",
                &(
                    "org.kde.StatusNotifierWatcher",
                    HostChange(value != 0),
                    Vec::<&str>::new(),
                ),
                maximum,
            )
        }
        20 => {
            let args = unsafe { body.value.menu_layout };
            let props = if args.properties.count == 0 {
                &[]
            } else {
                if args.properties.data.is_null() {
                    return Err(-22);
                }
                unsafe {
                    slice::from_raw_parts(args.properties.data, args.properties.count as usize)
                }
            };
            encode(
                spec,
                &names,
                "iias",
                &(args.parent_id, args.recursion_depth, Strings(props)),
                maximum,
            )
        }
        21 => {
            let args = unsafe { body.value.menu_group };
            let ids = if args.id_count == 0 {
                &[]
            } else {
                if args.ids.is_null() {
                    return Err(-22);
                }
                unsafe { slice::from_raw_parts(args.ids, args.id_count as usize) }
            };
            let props = if args.properties.count == 0 {
                &[]
            } else {
                if args.properties.data.is_null() {
                    return Err(-22);
                }
                unsafe {
                    slice::from_raw_parts(args.properties.data, args.properties.count as usize)
                }
            };
            encode(spec, &names, "aias", &(ids, Strings(props)), maximum)
        }
        22 => {
            let args = unsafe { body.value.menu_group };
            let ids = if args.id_count == 0 {
                &[]
            } else {
                if args.ids.is_null() {
                    return Err(-22);
                }
                unsafe { slice::from_raw_parts(args.ids, args.id_count as usize) }
            };
            encode(spec, &names, "ai", &ids, maximum)
        }
        23 => {
            let ev = unsafe { body.value.menu_event };
            if ev.data_is_i32 > 1 {
                return Err(-22);
            }
            let _ = unsafe { text(ev.event_id)? };
            if ev.data_is_i32 == 0 {
                let _ = unsafe { text(ev.data_text)? };
            }
            encode(spec, &names, "isvu", &MenuEventItem(&ev), maximum)
        }
        24 => {
            let list = unsafe { body.value.menu_events };
            let events = if list.count == 0 {
                &[]
            } else {
                if list.events.is_null() {
                    return Err(-22);
                }
                unsafe { slice::from_raw_parts(list.events, list.count as usize) }
            };
            for ev in events {
                if ev.data_is_i32 > 1 {
                    return Err(-22);
                }
                let _ = unsafe { text(ev.event_id)? };
                if ev.data_is_i32 == 0 {
                    let _ = unsafe { text(ev.data_text)? };
                }
            }
            encode(spec, &names, "a(isvu)", &MenuEventList(events), maximum)
        }
        _ => Err(-22),
    }
}
/// # Safety
/// All C descriptors and referenced byte/array extents are initialized, live and
/// immutable for this call. out points to an empty Message. No FD values exist.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn gb_bus_message_encode(
    spec: *const Spec,
    body: *const Body,
    maximum: u32,
    out: *mut Message,
) -> i32 {
    if spec.is_null() || body.is_null() || out.is_null() {
        return -22;
    }
    let out = unsafe { &mut *out };
    if !out.data.is_null() || out.length != 0 || out.capacity != 0 {
        return -22;
    }
    match unsafe { encoded(&*spec, &*body, maximum) } {
        Ok(bytes) => {
            let Ok(capacity) = u32::try_from(bytes.capacity()) else {
                return -75;
            };
            let (data, length, _) = bytes.into_raw_parts();
            *out = Message {
                data,
                length: length as u32,
                capacity,
            };
            0
        }
        Err(error) => error,
    }
}
/// # Safety
/// A successful encode owns this exact allocation until this release. C must
/// not mutate ownership fields, resize it or release a copy of the descriptor.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn gb_bus_message_release(message: *mut Message) {
    if let Some(message) = unsafe { message.as_mut() } {
        if !message.data.is_null() {
            drop(unsafe {
                Vec::from_raw_parts(
                    message.data,
                    message.length as usize,
                    message.capacity as usize,
                )
            });
        }
        *message = Message {
            data: std::ptr::null_mut(),
            length: 0,
            capacity: 0,
        };
    }
}
/// # Safety
/// value and its byte extent are a live immutable borrow for this call.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn gb_bus_name_validate(value: *const Bytes, kind: u32) -> i32 {
    if value.is_null() {
        return -22;
    }
    let Ok(value) = (unsafe { text(*value) }) else {
        return -71;
    };
    let valid = match kind {
        0 => zbus::names::BusName::try_from(value).is_ok(),
        1 => zbus::names::UniqueName::try_from(value).is_ok(),
        2 => ObjectPath::try_from(value).is_ok(),
        _ => return -22,
    };
    if valid { 0 } else { -71 }
}
