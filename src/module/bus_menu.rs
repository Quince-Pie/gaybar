//! Iterative, zero-recursion wire decoder for com.canonical.dbusmenu.
//! Enforces D-Bus marshalling, alignment, UTF-8, signature and 32/32/64 depth
//! rules on a fixed stack frame without recursive serde visitors.
use super::envelope::{Header, Packet, Span};
use std::slice;
use zbus::wire::ObjectPath;

const PROP_TYPE: u16 = 1 << 0;
const PROP_LABEL: u16 = 1 << 1;
const PROP_ENABLED: u16 = 1 << 2;
const PROP_VISIBLE: u16 = 1 << 3;
const PROP_ICON_NAME: u16 = 1 << 4;
const PROP_ICON_DATA: u16 = 1 << 5;
const PROP_SHORTCUT: u16 = 1 << 6;
const PROP_TOGGLE_TYPE: u16 = 1 << 7;
const PROP_TOGGLE_STATE: u16 = 1 << 8;
const PROP_CHILDREN_DISPLAY: u16 = 1 << 9;
const PROP_DISPOSITION: u16 = 1 << 10;

const ISSUE_DUPLICATE_PROP: u16 = 1 << 0;
const ISSUE_BAD_PROP_TYPE: u16 = 1 << 1;
const ISSUE_BAD_CHILD_VARIANT: u16 = 1 << 2;

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct MenuNode {
    pub id: i32,
    pub parent: u32,
    pub depth: u16,
    pub present: u16,
    pub usable: u16,
    pub issues: u16,
    pub toggle_state: i32,
    pub enabled: bool,
    pub visible: bool,
    pub pad: [u8; 2],
    pub kind_text: Span,
    pub label: Span,
    pub icon_name: Span,
    pub icon_data: Span,
    pub toggle_type: Span,
    pub children_display: Span,
    pub disposition: Span,
    pub shortcut_first: u32,
    pub shortcut_count: u32,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct MenuRemoved {
    pub id: i32,
    pub mask: u16,
    pub issues: u16,
}

#[repr(C)]
pub struct MenuView {
    pub revision: u32,
    pub item_id: i32,
    pub timestamp: u32,
    pub issues: u32,
    pub nodes: *mut MenuNode,
    pub node_count: u32,
    pub node_capacity: u32,
    pub shortcuts: *mut Span,
    pub shortcut_count: u32,
    pub shortcut_capacity: u32,
    pub removed: *mut MenuRemoved,
    pub removed_count: u32,
    pub removed_capacity: u32,
    pub ids: *mut i32,
    pub id_count: u32,
    pub id_capacity: u32,
}

impl Default for MenuView {
    fn default() -> Self {
        Self {
            revision: 0,
            item_id: 0,
            timestamp: 0,
            issues: 0,
            nodes: std::ptr::null_mut(),
            node_count: 0,
            node_capacity: 0,
            shortcuts: std::ptr::null_mut(),
            shortcut_count: 0,
            shortcut_capacity: 0,
            removed: std::ptr::null_mut(),
            removed_count: 0,
            removed_capacity: 0,
            ids: std::ptr::null_mut(),
            id_count: 0,
            id_capacity: 0,
        }
    }
}

fn prop_mask(name: &str) -> Option<u16> {
    match name {
        "type" => Some(PROP_TYPE),
        "label" => Some(PROP_LABEL),
        "enabled" => Some(PROP_ENABLED),
        "visible" => Some(PROP_VISIBLE),
        "icon-name" => Some(PROP_ICON_NAME),
        "icon-data" => Some(PROP_ICON_DATA),
        "shortcut" => Some(PROP_SHORTCUT),
        "toggle-type" => Some(PROP_TOGGLE_TYPE),
        "toggle-state" => Some(PROP_TOGGLE_STATE),
        "children-display" => Some(PROP_CHILDREN_DISPLAY),
        "disposition" => Some(PROP_DISPOSITION),
        _ => None,
    }
}

fn is_basic_type(b: u8) -> bool {
    matches!(
        b,
        b'y' | b'b' | b'n' | b'q' | b'i' | b'u' | b'x' | b't' | b'd' | b's' | b'o' | b'g'
    )
}

fn type_alignment(b: u8) -> Result<usize, i32> {
    match b {
        b'y' | b'g' | b'v' => Ok(1),
        b'n' | b'q' => Ok(2),
        b'b' | b'i' | b'u' | b's' | b'o' | b'a' => Ok(4),
        b'x' | b't' | b'd' | b'(' | b'{' => Ok(8),
        _ => Err(-71),
    }
}

#[derive(Clone, Copy)]
enum SigExpect {
    ArrayElem,
    StructFields { non_empty: bool },
    DictKey,
    DictVal,
    DictClose,
}

fn next_complete_type(sig: &[u8], start: usize) -> Result<usize, i32> {
    if start >= sig.len() || sig.len() > 255 {
        return Err(-71);
    }
    let mut stack = [SigExpect::ArrayElem; 64];
    let mut sp = 0usize;
    let mut a_depth = 0u8;
    let mut s_depth = 0u8;
    let mut i = start;

    loop {
        if i >= sig.len() {
            return Err(-71);
        }
        let b = sig[i];
        if sp > 0 {
            match stack[sp - 1] {
                SigExpect::DictClose => {
                    if b != b'}' {
                        return Err(-71);
                    }
                    i += 1;
                    sp -= 1;
                    while sp > 0 {
                        match stack[sp - 1] {
                            SigExpect::ArrayElem => {
                                a_depth -= 1;
                                sp -= 1;
                            }
                            SigExpect::DictVal => {
                                stack[sp - 1] = SigExpect::DictClose;
                                break;
                            }
                            SigExpect::StructFields { ref mut non_empty } => {
                                *non_empty = true;
                                break;
                            }
                            _ => break,
                        }
                    }
                    if sp == 0 {
                        return Ok(i);
                    }
                    continue;
                }
                SigExpect::StructFields { non_empty } if b == b')' => {
                    if !non_empty {
                        return Err(-71);
                    }
                    i += 1;
                    s_depth -= 1;
                    sp -= 1;
                    while sp > 0 {
                        match stack[sp - 1] {
                            SigExpect::ArrayElem => {
                                a_depth -= 1;
                                sp -= 1;
                            }
                            SigExpect::DictVal => {
                                stack[sp - 1] = SigExpect::DictClose;
                                break;
                            }
                            SigExpect::StructFields { ref mut non_empty } => {
                                *non_empty = true;
                                break;
                            }
                            _ => break,
                        }
                    }
                    if sp == 0 {
                        return Ok(i);
                    }
                    continue;
                }
                SigExpect::DictKey => {
                    if !is_basic_type(b) {
                        return Err(-71);
                    }
                    i += 1;
                    stack[sp - 1] = SigExpect::DictVal;
                    continue;
                }
                _ => {}
            }
        }

        match b {
            b'a' => {
                if a_depth >= 32 || sp >= 64 {
                    return Err(-71);
                }
                a_depth += 1;
                i += 1;
                if i < sig.len() && sig[i] == b'{' {
                    if sp + 1 >= 64 {
                        return Err(-71);
                    }
                    stack[sp] = SigExpect::ArrayElem;
                    sp += 1;
                    stack[sp] = SigExpect::DictKey;
                    sp += 1;
                    i += 1;
                } else {
                    stack[sp] = SigExpect::ArrayElem;
                    sp += 1;
                }
            }
            b'(' => {
                if s_depth >= 32 || sp >= 64 {
                    return Err(-71);
                }
                s_depth += 1;
                stack[sp] = SigExpect::StructFields { non_empty: false };
                sp += 1;
                i += 1;
            }
            b'{' => return Err(-71),
            _ if is_basic_type(b) || b == b'v' => {
                i += 1;
                while sp > 0 {
                    match stack[sp - 1] {
                        SigExpect::ArrayElem => {
                            a_depth -= 1;
                            sp -= 1;
                        }
                        SigExpect::DictVal => {
                            stack[sp - 1] = SigExpect::DictClose;
                            break;
                        }
                        SigExpect::StructFields { ref mut non_empty } => {
                            *non_empty = true;
                            break;
                        }
                        _ => break,
                    }
                }
                if sp == 0 {
                    return Ok(i);
                }
            }
            _ => return Err(-71),
        }
    }
}

fn validate_signature_list(sig: &[u8]) -> Result<(), i32> {
    if sig.len() > 255 {
        return Err(-71);
    }
    let mut pos = 0;
    while pos < sig.len() {
        pos = next_complete_type(sig, pos)?;
    }
    Ok(())
}

#[derive(Clone, Copy)]
enum SkipKind<'a> {
    Empty,
    Seq {
        sig: &'a [u8],
        idx: usize,
        bound: usize,
        a_depth: u8,
        s_depth: u8,
    },
    Array {
        elem: &'a [u8],
        bound: usize,
        a_depth: u8,
        s_depth: u8,
    },
}

struct Wire<'a> {
    payload: &'a [u8],
    body_offset: usize,
    pos: usize,
    big_endian: bool,
}

impl<'a> Wire<'a> {
    fn align_to(&mut self, align: usize, bound: usize) -> Result<(), i32> {
        let next = (self.pos.checked_add(align - 1).ok_or(-71)?) & !(align - 1);
        if next > bound {
            return Err(-71);
        }
        self.pos = next;
        Ok(())
    }

    fn read_u8(&mut self, bound: usize) -> Result<u8, i32> {
        if self.pos >= bound {
            return Err(-71);
        }
        let v = self.payload[self.pos];
        self.pos += 1;
        Ok(v)
    }

    fn read_u16(&mut self, bound: usize) -> Result<u16, i32> {
        self.align_to(2, bound)?;
        let end = self.pos.checked_add(2).ok_or(-71)?;
        if end > bound {
            return Err(-71);
        }
        let raw: [u8; 2] = self.payload[self.pos..end].try_into().unwrap();
        self.pos = end;
        Ok(if self.big_endian {
            u16::from_be_bytes(raw)
        } else {
            u16::from_le_bytes(raw)
        })
    }

    fn read_u32(&mut self, bound: usize) -> Result<u32, i32> {
        self.align_to(4, bound)?;
        let end = self.pos.checked_add(4).ok_or(-71)?;
        if end > bound {
            return Err(-71);
        }
        let raw: [u8; 4] = self.payload[self.pos..end].try_into().unwrap();
        self.pos = end;
        Ok(if self.big_endian {
            u32::from_be_bytes(raw)
        } else {
            u32::from_le_bytes(raw)
        })
    }

    fn read_i32(&mut self, bound: usize) -> Result<i32, i32> {
        Ok(self.read_u32(bound)? as i32)
    }

    fn read_bool(&mut self, bound: usize) -> Result<bool, i32> {
        let v = self.read_u32(bound)?;
        if v > 1 {
            return Err(-71);
        }
        Ok(v != 0)
    }

    fn read_u64(&mut self, bound: usize) -> Result<u64, i32> {
        self.align_to(8, bound)?;
        let end = self.pos.checked_add(8).ok_or(-71)?;
        if end > bound {
            return Err(-71);
        }
        let raw: [u8; 8] = self.payload[self.pos..end].try_into().unwrap();
        self.pos = end;
        Ok(if self.big_endian {
            u64::from_be_bytes(raw)
        } else {
            u64::from_le_bytes(raw)
        })
    }

    fn read_str_span(&mut self, bound: usize) -> Result<(&'a str, Span), i32> {
        let len = self.read_u32(bound)? as usize;
        let str_end = self.pos.checked_add(len).ok_or(-71)?;
        let nul_end = str_end.checked_add(1).ok_or(-71)?;
        if nul_end > bound || self.payload[str_end] != 0 {
            return Err(-71);
        }
        let slice = &self.payload[self.pos..str_end];
        if slice.contains(&0) {
            return Err(-71);
        }
        let s = std::str::from_utf8(slice).map_err(|_| -71)?;
        let offset =
            u32::try_from(self.body_offset.checked_add(self.pos).ok_or(-75)?).map_err(|_| -75)?;
        let length = u32::try_from(len).map_err(|_| -75)?;
        self.pos = nul_end;
        Ok((s, Span { offset, length }))
    }

    fn read_sig_bytes(&mut self, bound: usize) -> Result<&'a [u8], i32> {
        let len = self.read_u8(bound)? as usize;
        let sig_end = self.pos.checked_add(len).ok_or(-71)?;
        let nul_end = sig_end.checked_add(1).ok_or(-71)?;
        if nul_end > bound || self.payload[sig_end] != 0 {
            return Err(-71);
        }
        let sig = &self.payload[self.pos..sig_end];
        self.pos = nul_end;
        Ok(sig)
    }

    fn begin_array(&mut self, elem_first: u8, bound: usize) -> Result<usize, i32> {
        let byte_len = self.read_u32(bound)? as usize;
        if byte_len > (1 << 26) {
            return Err(-71);
        }
        let align = type_alignment(elem_first)?;
        self.align_to(align, bound)?;
        let arr_end = self.pos.checked_add(byte_len).ok_or(-71)?;
        if arr_end > bound {
            return Err(-71);
        }
        Ok(arr_end)
    }

    fn skip_value(
        &mut self,
        initial_sig: &'a [u8],
        bound: usize,
        base_a: u8,
        base_s: u8,
    ) -> Result<(), i32> {
        let mut stack = [SkipKind::Empty; 68];
        let mut sp = 1usize;
        stack[0] = SkipKind::Seq {
            sig: initial_sig,
            idx: 0,
            bound,
            a_depth: base_a,
            s_depth: base_s,
        };

        while sp > 0 {
            match stack[sp - 1] {
                SkipKind::Empty => {
                    sp -= 1;
                }
                SkipKind::Array {
                    elem,
                    bound: arr_end,
                    a_depth,
                    s_depth,
                } => {
                    if self.pos == arr_end {
                        sp -= 1;
                        continue;
                    }
                    if self.pos > arr_end || sp >= 66 {
                        return Err(-71);
                    }
                    stack[sp] = SkipKind::Seq {
                        sig: elem,
                        idx: 0,
                        bound: arr_end,
                        a_depth,
                        s_depth,
                    };
                    sp += 1;
                }
                SkipKind::Seq {
                    sig,
                    idx,
                    bound: seq_bound,
                    a_depth,
                    s_depth,
                } => {
                    if idx >= sig.len() {
                        sp -= 1;
                        continue;
                    }
                    let b = sig[idx];
                    match b {
                        b'y' => {
                            stack[sp - 1] = SkipKind::Seq {
                                sig,
                                idx: idx + 1,
                                bound: seq_bound,
                                a_depth,
                                s_depth,
                            };
                            let _ = self.read_u8(seq_bound)?;
                        }
                        b'b' => {
                            stack[sp - 1] = SkipKind::Seq {
                                sig,
                                idx: idx + 1,
                                bound: seq_bound,
                                a_depth,
                                s_depth,
                            };
                            let _ = self.read_bool(seq_bound)?;
                        }
                        b'n' | b'q' => {
                            stack[sp - 1] = SkipKind::Seq {
                                sig,
                                idx: idx + 1,
                                bound: seq_bound,
                                a_depth,
                                s_depth,
                            };
                            let _ = self.read_u16(seq_bound)?;
                        }
                        b'i' | b'u' => {
                            stack[sp - 1] = SkipKind::Seq {
                                sig,
                                idx: idx + 1,
                                bound: seq_bound,
                                a_depth,
                                s_depth,
                            };
                            let _ = self.read_u32(seq_bound)?;
                        }
                        b'x' | b't' | b'd' => {
                            stack[sp - 1] = SkipKind::Seq {
                                sig,
                                idx: idx + 1,
                                bound: seq_bound,
                                a_depth,
                                s_depth,
                            };
                            let _ = self.read_u64(seq_bound)?;
                        }
                        b's' => {
                            stack[sp - 1] = SkipKind::Seq {
                                sig,
                                idx: idx + 1,
                                bound: seq_bound,
                                a_depth,
                                s_depth,
                            };
                            let _ = self.read_str_span(seq_bound)?;
                        }
                        b'o' => {
                            stack[sp - 1] = SkipKind::Seq {
                                sig,
                                idx: idx + 1,
                                bound: seq_bound,
                                a_depth,
                                s_depth,
                            };
                            let (s, _) = self.read_str_span(seq_bound)?;
                            ObjectPath::try_from(s).map_err(|_| -71)?;
                        }
                        b'g' => {
                            stack[sp - 1] = SkipKind::Seq {
                                sig,
                                idx: idx + 1,
                                bound: seq_bound,
                                a_depth,
                                s_depth,
                            };
                            let g = self.read_sig_bytes(seq_bound)?;
                            validate_signature_list(g)?;
                        }
                        b'v' => {
                            if sp >= 65 {
                                return Err(-71);
                            }
                            stack[sp - 1] = SkipKind::Seq {
                                sig,
                                idx: idx + 1,
                                bound: seq_bound,
                                a_depth,
                                s_depth,
                            };
                            let vsig = self.read_sig_bytes(seq_bound)?;
                            if vsig.is_empty() || next_complete_type(vsig, 0)? != vsig.len() {
                                return Err(-71);
                            }
                            stack[sp] = SkipKind::Seq {
                                sig: vsig,
                                idx: 0,
                                bound: seq_bound,
                                a_depth,
                                s_depth,
                            };
                            sp += 1;
                        }
                        b'a' => {
                            if a_depth >= 32 || sp >= 65 {
                                return Err(-71);
                            }
                            let elem_end = next_complete_type(sig, idx + 1)?;
                            let elem = &sig[idx + 1..elem_end];
                            stack[sp - 1] = SkipKind::Seq {
                                sig,
                                idx: elem_end,
                                bound: seq_bound,
                                a_depth,
                                s_depth,
                            };
                            let arr_end = self.begin_array(elem[0], seq_bound)?;
                            if elem == b"y" {
                                self.pos = arr_end;
                            } else if self.pos < arr_end {
                                stack[sp] = SkipKind::Array {
                                    elem,
                                    bound: arr_end,
                                    a_depth: a_depth + 1,
                                    s_depth,
                                };
                                sp += 1;
                            }
                        }
                        b'(' | b'{' => {
                            let next_s = if b == b'(' {
                                if s_depth >= 32 {
                                    return Err(-71);
                                }
                                s_depth + 1
                            } else {
                                s_depth
                            };
                            if sp >= 65 {
                                return Err(-71);
                            }
                            let close_end = next_complete_type(sig, idx)?;
                            let inner = &sig[idx + 1..close_end - 1];
                            stack[sp - 1] = SkipKind::Seq {
                                sig,
                                idx: close_end,
                                bound: seq_bound,
                                a_depth,
                                s_depth,
                            };
                            self.align_to(8, seq_bound)?;
                            stack[sp] = SkipKind::Seq {
                                sig: inner,
                                idx: 0,
                                bound: seq_bound,
                                a_depth,
                                s_depth: next_s,
                            };
                            sp += 1;
                        }
                        _ => return Err(-71),
                    }
                }
            }
        }
        Ok(())
    }
}

struct Arena {
    limit: usize,
    used: usize,
    nodes: Vec<MenuNode>,
    shortcuts: Vec<Span>,
    removed: Vec<MenuRemoved>,
    ids: Vec<i32>,
    issues: u32,
}

impl Arena {
    fn new(limit: usize) -> Self {
        Self {
            limit,
            used: 0,
            nodes: Vec::new(),
            shortcuts: Vec::new(),
            removed: Vec::new(),
            ids: Vec::new(),
            issues: 0,
        }
    }

    fn push_checked<T: Copy>(
        vec: &mut Vec<T>,
        used: &mut usize,
        limit: usize,
        item: T,
    ) -> Result<u32, i32> {
        if vec.len() == vec.capacity() {
            let elem = size_of::<T>();
            let cur_cap = vec.capacity();
            let wanted = cur_cap.max(4).checked_mul(2).ok_or(-75)?;
            let available_bytes = limit.saturating_sub(*used);
            let max_new = available_bytes / elem;
            let next_cap = wanted.min(max_new);
            if next_cap <= cur_cap {
                return Err(-28);
            }
            let mut grown = Vec::new();
            if grown.try_reserve_exact(next_cap).is_err() {
                return Err(-12);
            }
            grown.extend_from_slice(vec);
            *used = *used - cur_cap * elem + grown.capacity() * elem;
            *vec = grown;
        }
        let idx = u32::try_from(vec.len()).map_err(|_| -75)?;
        vec.push(item);
        Ok(idx)
    }

    fn push_node(&mut self, node: MenuNode) -> Result<u32, i32> {
        Self::push_checked(&mut self.nodes, &mut self.used, self.limit, node)
    }

    fn push_shortcut(&mut self, span: Span) -> Result<u32, i32> {
        Self::push_checked(&mut self.shortcuts, &mut self.used, self.limit, span)
    }

    fn push_removed(&mut self, rem: MenuRemoved) -> Result<u32, i32> {
        Self::push_checked(&mut self.removed, &mut self.used, self.limit, rem)
    }

    fn push_id(&mut self, id: i32) -> Result<u32, i32> {
        Self::push_checked(&mut self.ids, &mut self.used, self.limit, id)
    }
}

fn read_properties_dict<'a>(
    wire: &mut Wire<'a>,
    bound: usize,
    base_a: u8,
    base_s: u8,
    node: &mut MenuNode,
    arena: &mut Arena,
) -> Result<(), i32> {
    if base_a >= 32 {
        return Err(-71);
    }
    let dict_end = wire.begin_array(b'{', bound)?;
    while wire.pos < dict_end {
        wire.align_to(8, dict_end)?;
        let (key, _) = wire.read_str_span(dict_end)?;
        let vsig = wire.read_sig_bytes(dict_end)?;
        if vsig.is_empty() || next_complete_type(vsig, 0)? != vsig.len() {
            return Err(-71);
        }
        let Some(mask) = prop_mask(key) else {
            wire.skip_value(vsig, dict_end, base_a + 1, base_s)?;
            continue;
        };
        if (node.present & mask) != 0 {
            node.issues |= ISSUE_DUPLICATE_PROP;
            node.usable &= !mask;
            arena.issues = arena.issues.saturating_add(1);
            wire.skip_value(vsig, dict_end, base_a + 1, base_s)?;
            continue;
        }
        node.present |= mask;
        match mask {
            PROP_TYPE
            | PROP_LABEL
            | PROP_ICON_NAME
            | PROP_TOGGLE_TYPE
            | PROP_CHILDREN_DISPLAY
            | PROP_DISPOSITION => {
                if vsig != b"s" {
                    node.issues |= ISSUE_BAD_PROP_TYPE;
                    arena.issues = arena.issues.saturating_add(1);
                    wire.skip_value(vsig, dict_end, base_a + 1, base_s)?;
                    continue;
                }
                let (_, sp) = wire.read_str_span(dict_end)?;
                match mask {
                    PROP_TYPE => node.kind_text = sp,
                    PROP_LABEL => node.label = sp,
                    PROP_ICON_NAME => node.icon_name = sp,
                    PROP_TOGGLE_TYPE => node.toggle_type = sp,
                    PROP_CHILDREN_DISPLAY => node.children_display = sp,
                    PROP_DISPOSITION => node.disposition = sp,
                    _ => unreachable!(),
                }
                node.usable |= mask;
            }
            PROP_ENABLED | PROP_VISIBLE => {
                if vsig != b"b" {
                    node.issues |= ISSUE_BAD_PROP_TYPE;
                    arena.issues = arena.issues.saturating_add(1);
                    wire.skip_value(vsig, dict_end, base_a + 1, base_s)?;
                    continue;
                }
                let v = wire.read_bool(dict_end)?;
                if mask == PROP_ENABLED {
                    node.enabled = v;
                } else {
                    node.visible = v;
                }
                node.usable |= mask;
            }
            PROP_TOGGLE_STATE => {
                if vsig != b"i" {
                    node.issues |= ISSUE_BAD_PROP_TYPE;
                    arena.issues = arena.issues.saturating_add(1);
                    wire.skip_value(vsig, dict_end, base_a + 1, base_s)?;
                    continue;
                }
                node.toggle_state = wire.read_i32(dict_end)?;
                node.usable |= mask;
            }
            PROP_ICON_DATA => {
                if vsig != b"ay" {
                    node.issues |= ISSUE_BAD_PROP_TYPE;
                    arena.issues = arena.issues.saturating_add(1);
                    wire.skip_value(vsig, dict_end, base_a + 1, base_s)?;
                    continue;
                }
                if base_a + 1 >= 32 {
                    return Err(-71);
                }
                let ay_end = wire.begin_array(b'y', dict_end)?;
                let len = ay_end - wire.pos;
                let offset = u32::try_from(wire.body_offset.checked_add(wire.pos).ok_or(-75)?)
                    .map_err(|_| -75)?;
                let length = u32::try_from(len).map_err(|_| -75)?;
                wire.pos = ay_end;
                node.icon_data = Span { offset, length };
                node.usable |= mask;
            }
            PROP_SHORTCUT => {
                if vsig != b"aas" {
                    node.issues |= ISSUE_BAD_PROP_TYPE;
                    arena.issues = arena.issues.saturating_add(1);
                    wire.skip_value(vsig, dict_end, base_a + 1, base_s)?;
                    continue;
                }
                if base_a + 2 >= 32 {
                    return Err(-71);
                }
                let outer_end = wire.begin_array(b'a', dict_end)?;
                let first_idx = u32::try_from(arena.shortcuts.len()).map_err(|_| -75)?;
                let mut chord_count = 0u32;
                let mut first_chord = true;
                while wire.pos < outer_end {
                    let inner_end = wire.begin_array(b's', outer_end)?;
                    while wire.pos < inner_end {
                        let (_, sp) = wire.read_str_span(inner_end)?;
                        if first_chord {
                            arena.push_shortcut(sp)?;
                            chord_count = chord_count.checked_add(1).ok_or(-75)?;
                        }
                    }
                    if wire.pos != inner_end {
                        return Err(-71);
                    }
                    first_chord = false;
                }
                if wire.pos != outer_end {
                    return Err(-71);
                }
                node.shortcut_first = first_idx;
                node.shortcut_count = chord_count;
                node.usable |= mask;
            }
            _ => unreachable!(),
        }
    }
    if wire.pos != dict_end {
        return Err(-71);
    }
    Ok(())
}

#[derive(Clone, Copy)]
struct LayoutFrame {
    parent_idx: u32,
    array_end: usize,
    depth: u16,
}

fn decode_layout(wire: &mut Wire<'_>, payload_end: usize, arena: &mut Arena) -> Result<u32, i32> {
    let revision = wire.read_u32(payload_end)?;
    wire.align_to(8, payload_end)?;

    let mut node = MenuNode {
        id: wire.read_i32(payload_end)?,
        parent: u32::MAX,
        depth: 0,
        enabled: true,
        visible: true,
        toggle_state: -1,
        ..MenuNode::default()
    };
    read_properties_dict(wire, payload_end, 0, 1, &mut node, arena)?;
    let children_end = wire.begin_array(b'v', payload_end)?;
    let root_idx = arena.push_node(node)?;

    let mut frames = [LayoutFrame {
        parent_idx: 0,
        array_end: 0,
        depth: 0,
    }; 32];
    let mut fp = 0usize;
    if wire.pos < children_end {
        frames[0] = LayoutFrame {
            parent_idx: root_idx,
            array_end: children_end,
            depth: 1,
        };
        fp = 1;
    }

    while fp > 0 {
        let cur = frames[fp - 1];
        if wire.pos == cur.array_end {
            fp -= 1;
            continue;
        }
        if wire.pos > cur.array_end {
            return Err(-71);
        }
        let vsig = wire.read_sig_bytes(cur.array_end)?;
        if vsig.is_empty() || next_complete_type(vsig, 0)? != vsig.len() {
            return Err(-71);
        }
        let cur_depth = fp as u8;
        if vsig != b"(ia{sv}av)" {
            arena.nodes[cur.parent_idx as usize].issues |= ISSUE_BAD_CHILD_VARIANT;
            arena.issues = arena.issues.saturating_add(1);
            wire.skip_value(vsig, cur.array_end, cur_depth, cur_depth)?;
            continue;
        }
        if cur_depth >= 32 {
            return Err(-71);
        }
        wire.align_to(8, cur.array_end)?;
        let mut child = MenuNode {
            id: wire.read_i32(cur.array_end)?,
            parent: cur.parent_idx,
            depth: cur.depth,
            enabled: true,
            visible: true,
            toggle_state: -1,
            ..MenuNode::default()
        };
        read_properties_dict(
            wire,
            cur.array_end,
            cur_depth,
            cur_depth + 1,
            &mut child,
            arena,
        )?;
        let sub_end = wire.begin_array(b'v', cur.array_end)?;
        let idx = arena.push_node(child)?;
        if wire.pos < sub_end {
            if fp >= 32 {
                return Err(-71);
            }
            frames[fp] = LayoutFrame {
                parent_idx: idx,
                array_end: sub_end,
                depth: cur.depth.saturating_add(1),
            };
            fp += 1;
        }
    }

    if wire.pos != payload_end {
        return Err(-71);
    }
    Ok(revision)
}

fn decode_group_props(wire: &mut Wire<'_>, bound: usize, arena: &mut Arena) -> Result<(), i32> {
    let arr_end = wire.begin_array(b'(', bound)?;
    while wire.pos < arr_end {
        wire.align_to(8, arr_end)?;
        let mut node = MenuNode {
            id: wire.read_i32(arr_end)?,
            parent: u32::MAX,
            depth: 0,
            enabled: true,
            visible: true,
            toggle_state: -1,
            ..MenuNode::default()
        };
        read_properties_dict(wire, arr_end, 1, 1, &mut node, arena)?;
        arena.push_node(node)?;
    }
    if wire.pos != arr_end {
        return Err(-71);
    }
    Ok(())
}

fn decode_removed_props(wire: &mut Wire<'_>, bound: usize, arena: &mut Arena) -> Result<(), i32> {
    let arr_end = wire.begin_array(b'(', bound)?;
    while wire.pos < arr_end {
        wire.align_to(8, arr_end)?;
        let id = wire.read_i32(arr_end)?;
        let names_end = wire.begin_array(b's', arr_end)?;
        let mut mask = 0u16;
        let mut issues = 0u16;
        while wire.pos < names_end {
            let (name, _) = wire.read_str_span(names_end)?;
            if let Some(bit) = prop_mask(name) {
                if (mask & bit) != 0 {
                    issues |= ISSUE_DUPLICATE_PROP;
                }
                mask |= bit;
            }
        }
        if wire.pos != names_end {
            return Err(-71);
        }
        arena.push_removed(MenuRemoved { id, mask, issues })?;
    }
    if wire.pos != arr_end {
        return Err(-71);
    }
    Ok(())
}

fn prepare(
    bytes: &[u8],
    body_offset: usize,
    header: &Header,
    kind: u32,
    big_endian: bool,
    allocation: usize,
) -> Result<(u32, i32, u32, Arena), i32> {
    let expected: &[u8] = match kind {
        0 => b"u(ia{sv}av)",
        1 => b"a(ia{sv})",
        2 => b"a(ia{sv})a(ias)",
        3 => b"ui",
        4 => b"iu",
        5 => b"ai",
        _ => return Err(-22),
    };
    let sig_start = header.signature.offset as usize;
    let sig_end = sig_start
        .checked_add(header.signature.length as usize)
        .ok_or(-71)?;
    if bytes.get(sig_start..sig_end) != Some(expected) || body_offset > bytes.len() {
        return Err(-71);
    }
    let payload = &bytes[body_offset..];
    let payload_end = payload.len();
    let mut wire = Wire {
        payload,
        body_offset,
        pos: 0,
        big_endian,
    };
    let mut arena = Arena::new(allocation);
    let mut revision = 0u32;
    let mut item_id = 0i32;
    let mut timestamp = 0u32;

    match kind {
        0 => {
            revision = decode_layout(&mut wire, payload_end, &mut arena)?;
        }
        1 => {
            decode_group_props(&mut wire, payload_end, &mut arena)?;
            if wire.pos != payload_end {
                return Err(-71);
            }
        }
        2 => {
            decode_group_props(&mut wire, payload_end, &mut arena)?;
            decode_removed_props(&mut wire, payload_end, &mut arena)?;
            if wire.pos != payload_end {
                return Err(-71);
            }
        }
        3 => {
            revision = wire.read_u32(payload_end)?;
            item_id = wire.read_i32(payload_end)?;
            if wire.pos != payload_end {
                return Err(-71);
            }
        }
        4 => {
            item_id = wire.read_i32(payload_end)?;
            timestamp = wire.read_u32(payload_end)?;
            if wire.pos != payload_end {
                return Err(-71);
            }
        }
        5 => {
            let arr_end = wire.begin_array(b'i', payload_end)?;
            while wire.pos < arr_end {
                let id = wire.read_i32(arr_end)?;
                arena.push_id(id)?;
            }
            if wire.pos != payload_end {
                return Err(-71);
            }
        }
        _ => unreachable!(),
    }

    Ok((revision, item_id, timestamp, arena))
}

fn into_raw_vec<T>(vec: Vec<T>) -> Result<(*mut T, u32, u32), i32> {
    if vec.capacity() == 0 {
        return Ok((std::ptr::null_mut(), 0, 0));
    }
    let cap = u32::try_from(vec.capacity()).map_err(|_| -75)?;
    let (ptr, len, _) = vec.into_raw_parts();
    Ok((ptr, len as u32, cap))
}

/// # Safety
/// packet/header describe a valid current transport packet; out is zero-initialized
/// and owns no allocations.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn gb_bus_menu_read(
    packet: *const Packet,
    header: *const Header,
    kind: u32,
    allocation: u32,
    out: *mut MenuView,
) -> i32 {
    if packet.is_null() || header.is_null() || out.is_null() {
        return -22;
    }
    let packet = unsafe { &*packet };
    let out = unsafe { &mut *out };
    if packet.bytes.data.is_null()
        || !out.nodes.is_null()
        || !out.shortcuts.is_null()
        || !out.removed.is_null()
        || !out.ids.is_null()
    {
        return -22;
    }
    let bytes = unsafe { slice::from_raw_parts(packet.bytes.data, packet.bytes.length as usize) };
    match prepare(
        bytes,
        packet.body_offset as usize,
        unsafe { &*header },
        kind,
        packet.big_endian,
        allocation as usize,
    ) {
        Ok((revision, item_id, timestamp, arena)) => {
            let Ok((nodes, node_count, node_capacity)) = into_raw_vec(arena.nodes) else {
                return -75;
            };
            let Ok((shortcuts, shortcut_count, shortcut_capacity)) = into_raw_vec(arena.shortcuts)
            else {
                if !nodes.is_null() {
                    drop(unsafe {
                        Vec::from_raw_parts(nodes, node_count as usize, node_capacity as usize)
                    });
                }
                return -75;
            };
            let Ok((removed, removed_count, removed_capacity)) = into_raw_vec(arena.removed) else {
                if !nodes.is_null() {
                    drop(unsafe {
                        Vec::from_raw_parts(nodes, node_count as usize, node_capacity as usize)
                    });
                }
                if !shortcuts.is_null() {
                    drop(unsafe {
                        Vec::from_raw_parts(
                            shortcuts,
                            shortcut_count as usize,
                            shortcut_capacity as usize,
                        )
                    });
                }
                return -75;
            };
            let Ok((ids, id_count, id_capacity)) = into_raw_vec(arena.ids) else {
                if !nodes.is_null() {
                    drop(unsafe {
                        Vec::from_raw_parts(nodes, node_count as usize, node_capacity as usize)
                    });
                }
                if !shortcuts.is_null() {
                    drop(unsafe {
                        Vec::from_raw_parts(
                            shortcuts,
                            shortcut_count as usize,
                            shortcut_capacity as usize,
                        )
                    });
                }
                if !removed.is_null() {
                    drop(unsafe {
                        Vec::from_raw_parts(
                            removed,
                            removed_count as usize,
                            removed_capacity as usize,
                        )
                    });
                }
                return -75;
            };
            *out = MenuView {
                revision,
                item_id,
                timestamp,
                issues: arena.issues,
                nodes,
                node_count,
                node_capacity,
                shortcuts,
                shortcut_count,
                shortcut_capacity,
                removed,
                removed_count,
                removed_capacity,
                ids,
                id_count,
                id_capacity,
            };
            0
        }
        Err(err) => err,
    }
}

/// # Safety
/// view was populated by gb_bus_menu_read or is zero-initialized.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn gb_bus_menu_release(view: *mut MenuView) {
    if let Some(view) = unsafe { view.as_mut() } {
        if !view.nodes.is_null() {
            drop(unsafe {
                Vec::from_raw_parts(
                    view.nodes,
                    view.node_count as usize,
                    view.node_capacity as usize,
                )
            });
        }
        if !view.shortcuts.is_null() {
            drop(unsafe {
                Vec::from_raw_parts(
                    view.shortcuts,
                    view.shortcut_count as usize,
                    view.shortcut_capacity as usize,
                )
            });
        }
        if !view.removed.is_null() {
            drop(unsafe {
                Vec::from_raw_parts(
                    view.removed,
                    view.removed_count as usize,
                    view.removed_capacity as usize,
                )
            });
        }
        if !view.ids.is_null() {
            drop(unsafe {
                Vec::from_raw_parts(view.ids, view.id_count as usize, view.id_capacity as usize)
            });
        }
        *view = MenuView::default();
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde::{Serialize, Serializer, ser::SerializeMap};
    use std::collections::BTreeMap;
    use zbus::wire::{
        Endian, Signature, Type, Variant, as_variant::Serialize as V, serialized::Context,
    };

    #[derive(Clone)]
    struct TestNode {
        id: i32,
        label: &'static str,
        enabled: bool,
        shortcut: Vec<Vec<&'static str>>,
        icon_data: Vec<u8>,
        bad_child: bool,
        children: Vec<TestNode>,
    }

    impl Type for TestNode {
        const SIGNATURE: &'static Signature =
            <(i32, BTreeMap<&str, Variant<'_>>, Vec<Variant<'_>>)>::SIGNATURE;
    }

    impl Serialize for TestNode {
        fn serialize<S: Serializer>(&self, serializer: S) -> Result<S::Ok, S::Error> {
            use serde::ser::SerializeTuple;
            let mut tup = serializer.serialize_tuple(3)?;
            tup.serialize_element(&self.id)?;
            struct Props<'a>(&'a TestNode);
            impl Type for Props<'_> {
                const SIGNATURE: &'static Signature = <BTreeMap<&str, Variant<'_>>>::SIGNATURE;
            }
            impl Serialize for Props<'_> {
                fn serialize<S2: Serializer>(&self, s2: S2) -> Result<S2::Ok, S2::Error> {
                    let mut count = 2;
                    if !self.0.shortcut.is_empty() {
                        count += 1;
                    }
                    if !self.0.icon_data.is_empty() {
                        count += 1;
                    }
                    count += 1; // unknown complex vendor prop
                    let mut map = s2.serialize_map(Some(count))?;
                    map.serialize_entry("label", &V(&self.0.label))?;
                    map.serialize_entry("enabled", &V(&self.0.enabled))?;
                    if !self.0.shortcut.is_empty() {
                        map.serialize_entry("shortcut", &V(&self.0.shortcut))?;
                    }
                    if !self.0.icon_data.is_empty() {
                        map.serialize_entry("icon-data", &V(&self.0.icon_data))?;
                    }
                    map.serialize_entry("x-vendor-tuple", &V(&(42i32, vec!["ignore", "me"])))?;
                    map.end()
                }
            }
            tup.serialize_element(&Props(self))?;
            struct Kids<'a>(&'a TestNode);
            impl Type for Kids<'_> {
                const SIGNATURE: &'static Signature = <Vec<Variant<'_>>>::SIGNATURE;
            }
            impl Serialize for Kids<'_> {
                fn serialize<S2: Serializer>(&self, s2: S2) -> Result<S2::Ok, S2::Error> {
                    use serde::ser::SerializeSeq;
                    let extra = usize::from(self.0.bad_child);
                    let mut seq = s2.serialize_seq(Some(self.0.children.len() + extra))?;
                    if self.0.bad_child {
                        seq.serialize_element(&V(&"wrong-child-variant"))?;
                    }
                    for c in &self.0.children {
                        seq.serialize_element(&V(c))?;
                    }
                    seq.end()
                }
            }
            tup.serialize_element(&Kids(self))?;
            tup.end()
        }
    }

    fn make_packet_with_sig(sig: &[u8], payload: &[u8]) -> (Vec<u8>, Header) {
        let mut buf = Vec::new();
        buf.extend_from_slice(sig);
        while buf.len() % 8 != 0 {
            buf.push(0);
        }
        let body_offset = buf.len();
        buf.extend_from_slice(payload);
        let h = Header {
            signature: Span {
                offset: 0,
                length: sig.len() as u32,
            },
            ..Header::default()
        };
        let _ = body_offset;
        (buf, h)
    }

    #[test]
    fn iterative_deep_layout_and_signals_both_endians() {
        for endian in [Endian::Little, Endian::Big] {
            let mut cur = TestNode {
                id: 18,
                label: "_Leaf",
                enabled: false,
                shortcut: vec![vec!["Control", "Shift", "Q"]],
                icon_data: vec![0x89, b'P', b'N', b'G'],
                bad_child: false,
                children: vec![],
            };
            for d in (1..18).rev() {
                cur = TestNode {
                    id: d,
                    label: "Sub_menu",
                    enabled: true,
                    shortcut: vec![],
                    icon_data: vec![],
                    bad_child: d == 1,
                    children: vec![cur],
                };
            }
            let root = TestNode {
                id: 0,
                label: "",
                enabled: true,
                shortcut: vec![],
                icon_data: vec![],
                bad_child: false,
                children: vec![cur],
            };

            let body = (77u32, root);
            let encoded = zbus::wire::to_bytes(Context::new(endian, 0), &body).unwrap();
            let sig = b"u(ia{sv}av)";
            let (buf, hdr) = make_packet_with_sig(sig, encoded.bytes());
            let body_offset = (sig.len() + 7) & !7;
            let (rev, _, _, arena) =
                prepare(&buf, body_offset, &hdr, 0, endian == Endian::Big, 65536).unwrap();
            assert_eq!(rev, 77);
            assert_eq!(arena.nodes.len(), 19);
            assert_eq!(arena.nodes[0].id, 0);
            assert_eq!(arena.nodes[1].id, 1);
            assert_eq!(
                arena.nodes[1].issues & ISSUE_BAD_CHILD_VARIANT,
                ISSUE_BAD_CHILD_VARIANT
            );
            assert_eq!(arena.nodes[18].id, 18);
            assert_eq!(arena.nodes[18].depth, 18);
            assert!(!arena.nodes[18].enabled);
            assert_eq!(arena.nodes[18].shortcut_count, 3);
            assert_eq!(arena.nodes[18].icon_data.length, 4);

            // Empty struct arrays alignment check on ItemsPropertiesUpdated: a(ia{sv})a(ias)
            let empty_updated: Vec<(i32, BTreeMap<&str, Variant<'_>>)> = Vec::new();
            let removed = vec![(12i32, vec!["label", "icon-data", "unknown"])];
            let sig_upd = b"a(ia{sv})a(ias)";
            let enc_upd =
                zbus::wire::to_bytes(Context::new(endian, 0), &(empty_updated, removed)).unwrap();
            let (buf_u, hdr_u) = make_packet_with_sig(sig_upd, enc_upd.bytes());
            let (_, _, _, arena_u) = prepare(
                &buf_u,
                (sig_upd.len() + 7) & !7,
                &hdr_u,
                2,
                endian == Endian::Big,
                4096,
            )
            .unwrap();
            assert_eq!(arena_u.nodes.len(), 0);
            assert_eq!(arena_u.removed.len(), 1);
            assert_eq!(arena_u.removed[0].id, 12);
            assert_eq!(arena_u.removed[0].mask, PROP_LABEL | PROP_ICON_DATA);
        }
    }
}
