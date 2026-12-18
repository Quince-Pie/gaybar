//! A client may describe the lenses on its own layer-shell popups. Only
//! niri's render pass ever acquires a texture of the scene under them.
use std::sync::{Arc, Mutex};

use smithay::wayland::compositor::{with_states, Cacheable, SurfaceData};
use wayland_server::{Client, DataInit, Dispatch, DisplayHandle, GlobalDispatch, New, Resource};

use crate::niri::{ClientState, State};

mod wire {
    #![allow(dead_code, non_camel_case_types, unused_unsafe, unused_variables)]
    #![allow(non_upper_case_globals, non_snake_case, unused_imports, clippy::all)]
    use smithay::reexports::wayland_server;
    use wayland_server::protocol::*;
    pub mod __interfaces {
        use wayland_server::protocol::__interfaces::*;
        wayland_scanner::generate_interfaces!("resources/gaybar-live-glass-v2.xml");
    }
    use self::__interfaces::*;
    wayland_scanner::generate_server_code!("resources/gaybar-live-glass-v2.xml");
}

use wire::gaybar_live_glass_group_v2::{Error, GaybarLiveGlassGroupV2 as Group, Request};
use wire::gaybar_live_glass_manager_v2::{
    GaybarLiveGlassManagerV2 as Manager, Request as ManagerRequest,
};

#[path = "glass_budget.rs"]
pub mod budget;
use budget::{Account, Lease, Pool};
use smithay::desktop::{find_popup_root_surface, PopupManager};
use smithay::reexports::calloop::channel;
use std::collections::HashMap;
use std::sync::{
    atomic::{AtomicU8, Ordering::Relaxed},
    Weak,
};
use wayland_server::{backend::ClientId, protocol::wl_surface::WlSurface};

use crate::render_helpers::RenderTarget;
type Wake = channel::Sender<(Weak<Submission>, usize)>;

struct Registry {
    wake: Wake,
    shared: Arc<Pool>,
    per_client: usize,
    work: u64,
    clients: Mutex<HashMap<ClientId, Weak<Account>>>,
}

pub fn register(niri: &crate::niri::Niri) {
    let (wake, rx) = channel::channel::<(Weak<Submission>, usize)>();
    // Deliver failures outside render traversal and wake even an idle output.
    // A replacement commit or role destruction cancels the old notification.
    if niri
        .event_loop
        .insert_source(rx, |event, _, state| {
            let channel::Event::Msg((weak, target)) = event else {
                return;
            };
            let Some(sub) = weak.upgrade() else { return };
            let Ok(surface) = sub.surface.upgrade() else {
                return;
            };
            let valid = with_states(&surface, |s| {
                current(s)
                    .and_then(|m| m.submission)
                    .is_some_and(|active| Arc::ptr_eq(&active, &sub))
            });
            if !valid {
                return;
            }
            let Some(popup) = state.niri.popups.find_popup(&surface) else {
                return;
            };
            let Ok(root) = find_popup_root_surface(&popup) else {
                return;
            };
            match sub.recovery[target].dispatch() {
                Action::None => return,
                Action::Dismiss => {
                    warn!("dismissing popup after live material failure");
                    let _ = PopupManager::dismiss_popup(&root, &popup);
                }
                Action::Retry => {}
            }
            state.niri.queue_redraw_all();
        })
        .is_err()
    {
        error!("could not register the glass recovery source");
        return;
    }
    fn setting(name: &str, default: usize) -> usize {
        std::env::var(name)
            .ok()
            .and_then(|v| v.parse().ok())
            .unwrap_or(default)
    }
    let total = setting("NIRI_GLASS_MIB", 512).saturating_mul(1 << 20);
    let per_client = setting("NIRI_GLASS_CLIENT_MIB", 256)
        .saturating_mul(1 << 20)
        .min(total);
    let work = setting("NIRI_GLASS_WORK", 64 << 20) as u64;
    if per_client == 0 || work == 0 {
        return;
    }
    niri.display_handle.create_global::<State, Manager, _>(
        1,
        Registry {
            wake,
            shared: Arc::new(Pool::new(total)),
            per_client,
            work,
            clients: Mutex::default(),
        },
    );
}

// All transitions run on niri's event thread. Cacheable requires thread-safe
// storage. A transient failure is retried once on a fresh rendering pass.
#[derive(Debug, Default)]
pub struct Recovery(AtomicU8);
#[derive(Debug, PartialEq)]
pub enum Action {
    None,
    Retry,
    Dismiss,
}
impl Recovery {
    const IDLE: u8 = 0;
    const PENDING: u8 = 1;
    const RETRYING: u8 = 2;
    const FAILED: u8 = 3;
    pub fn fail(&self) -> bool {
        match self.0.load(Relaxed) {
            Self::IDLE => self.0.store(Self::PENDING, Relaxed),
            Self::RETRYING => self.0.store(Self::FAILED, Relaxed),
            _ => return false,
        }
        true
    }
    pub fn dispatch(&self) -> Action {
        match self.0.load(Relaxed) {
            Self::PENDING => {
                self.0.store(Self::RETRYING, Relaxed);
                Action::Retry
            }
            Self::FAILED => Action::Dismiss,
            _ => Action::None,
        }
    }
    pub fn recovered(&self) {
        let _ = self
            .0
            .compare_exchange(Self::RETRYING, Self::IDLE, Relaxed, Relaxed);
    }
}

#[derive(Debug)]
struct Submission {
    surface: wayland_server::Weak<WlSurface>,
    wake: Wake,
    recovery: [Recovery; RenderTarget::COUNT],
}

struct ManagerData {
    owner: Arc<Account>,
    wake: Wake,
}

#[derive(Debug)]
struct Geometry {
    lenses: Vec<[f64; 5]>,
    storage: Lease,
    refused: bool,
}
impl Geometry {
    fn new(owner: &Arc<Account>) -> Self {
        Self {
            lenses: Vec::new(),
            storage: owner.reserve(0).unwrap(),
            refused: false,
        }
    }
    fn push(&mut self, rect: [f64; 5]) -> bool {
        if self.refused {
            return false;
        }
        let n = self.lenses.len();
        if n == self.lenses.capacity() {
            let capacity = n.saturating_mul(2).max(1);
            let bytes = capacity.saturating_mul(size_of::<[f64; 5]>());
            if !self.storage.resize(bytes) || self.lenses.try_reserve_exact(capacity - n).is_err() {
                self.refused = true;
                return false;
            }
        }
        self.lenses.push(rect);
        true
    }
}

#[derive(Debug, Clone, Copy, PartialEq)]
#[repr(C)]
pub struct Style {
    pub kind: u32,
    pub hover: u32,
    pub press: u32,
    pub flags: u32,
    pub tint: f32,
    pub spacing: f32,
    pub press_x: f32,
    pub press_y: f32,
    pub lift: f32,
    pub glow: f32,
    pub spread: f32,
}

#[derive(Debug, Clone)]
pub struct Material {
    pub style: Style,
    geometry: Arc<Geometry>,
    submission: Option<Arc<Submission>>,
    pub target: usize,
}

impl PartialEq for Material {
    fn eq(&self, other: &Self) -> bool {
        self.target == other.target
            && self.style == other.style
            && Arc::ptr_eq(&self.geometry, &other.geometry)
            && match (&self.submission, &other.submission) {
                (Some(a), Some(b)) => Arc::ptr_eq(a, b),
                (None, None) => true,
                _ => false,
            }
    }
}

#[derive(Clone, Default)]
struct Pending(Option<Material>);

impl Cacheable for Pending {
    fn commit(&mut self, _: &DisplayHandle) -> Self {
        self.clone()
    }

    fn merge_into(self, into: &mut Self, _: &DisplayHandle) {
        *into = self;
    }
}

pub fn current(states: &SurfaceData) -> Option<Material> {
    states
        .cached_state
        .has::<Pending>()
        .then(|| states.cached_state.get::<Pending>().current().0.clone())
        .flatten()
}

impl Material {
    pub fn owner(&self) -> &Arc<Account> {
        self.geometry.storage.owner()
    }
    pub fn lenses(&self) -> &[[f64; 5]] {
        &self.geometry.lenses
    }
    pub fn refused(&self) -> bool {
        self.geometry.refused
    }
    pub fn fail(&self) {
        if let Some(sub) = &self.submission {
            if sub.recovery[self.target].fail() {
                let _ = sub.wake.send((Arc::downgrade(sub), self.target));
            }
        }
    }
    pub fn recovered(&self) {
        if let Some(sub) = &self.submission {
            sub.recovery[self.target].recovered();
        }
    }
    #[cfg(test)]
    pub fn fixture(style: Style, lenses: Vec<[f64; 5]>) -> Self {
        let account = Account::new(Arc::new(Pool::new(512 << 20)), 256 << 20, 64 << 20);
        let mut geometry = Geometry::new(&account);
        for lens in lenses {
            assert!(geometry.push(lens));
        }
        Self {
            style,
            geometry: Arc::new(geometry),
            submission: None,
            target: 0,
        }
    }
}

struct Builder {
    geometry: Arc<Geometry>,
    wake: Wake,
    count: u32,
    sealed: bool,
}
impl GlobalDispatch<Manager, Registry> for State {
    fn bind(
        _: &mut State,
        _: &DisplayHandle,
        client: &Client,
        manager: New<Manager>,
        registry: &Registry,
        init: &mut DataInit<'_, State>,
    ) {
        let mut clients = registry.clients.lock().unwrap();
        clients.retain(|_, owner| owner.strong_count() != 0);
        let entry = clients.entry(client.id()).or_default();
        let owner = entry.upgrade().unwrap_or_else(|| {
            let account = Account::new(registry.shared.clone(), registry.per_client, registry.work);
            *entry = Arc::downgrade(&account);
            account
        });
        init.init(
            manager,
            ManagerData {
                owner,
                wake: registry.wake.clone(),
            },
        );
    }

    fn can_view(client: Client, _: &Registry) -> bool {
        client
            .get_data::<ClientState>()
            .is_some_and(|state| !state.restricted)
    }
}

impl Dispatch<Manager, ManagerData> for State {
    fn request(
        _: &mut State,
        _: &Client,
        _: &Manager,
        request: ManagerRequest,
        state: &ManagerData,
        _: &DisplayHandle,
        init: &mut DataInit<'_, State>,
    ) {
        match request {
            ManagerRequest::Destroy => (),
            ManagerRequest::CreateGroup { id } => {
                init.init(
                    id,
                    Mutex::new(Builder {
                        geometry: Arc::new(Geometry::new(&state.owner)),
                        wake: state.wake.clone(),
                        count: 0,
                        sealed: false,
                    }),
                );
            }
            ManagerRequest::Clear { surface } => with_states(&surface, |states| {
                states.cached_state.get::<Pending>().pending().0 = None;
            }),
        }
    }
}

impl Dispatch<Group, Mutex<Builder>> for State {
    fn request(
        _: &mut State,
        _: &Client,
        group: &Group,
        request: Request,
        data: &Mutex<Builder>,
        _: &DisplayHandle,
        _: &mut DataInit<'_, State>,
    ) {
        match request {
            Request::Destroy => (),
            Request::Add {
                x,
                y,
                width,
                height,
                radius,
            } => {
                let mut builder = data.lock().unwrap();
                if builder.sealed {
                    group.post_error(Error::Sealed, "glass group has already been applied");
                    return;
                }
                if width < 0. || height < 0. || (radius < 0. && radius != -1.) {
                    group.post_error(Error::Invalid, "invalid glass dimensions");
                    return;
                }
                let Some(count) = builder.count.checked_add(1) else {
                    group.post_error(Error::Invalid, "lens ordinal overflow");
                    return;
                };
                builder.count = count;
                // The first apply freezes the collection, including any
                // admission failure. Never publish the successful prefix.
                let geometry = Arc::get_mut(&mut builder.geometry).unwrap();
                geometry.push([x, y, width, height, radius]);
            }
            Request::Apply {
                surface,
                kind,
                tint,
                spacing,
                hover,
                press,
                flags,
                press_x,
                press_y,
                lift,
                glow,
                spread,
            } => {
                let mut builder = data.lock().unwrap();
                let kind = u32::from(kind);
                if !(1..=8).contains(&kind)
                    || tint > 65536
                    || spacing < 0.
                    || hover.max(press) > builder.count
                    || flags > 3
                    || !(-16384..=98304).contains(&lift)
                    || glow > 65536
                    || spread > 262144
                {
                    group.post_error(Error::Invalid, "invalid glass material or control");
                    return;
                }
                builder.sealed = true;
                let style = Style {
                    kind,
                    hover,
                    press,
                    flags,
                    tint: tint as f32 / 65536.,
                    spacing: spacing as f32,
                    press_x: press_x as f32,
                    press_y: press_y as f32,
                    lift: lift as f32 / 65536.,
                    glow: glow as f32 / 65536.,
                    spread: spread as f32 / 65536.,
                };
                let pending = (builder.count != 0).then(|| Material {
                    style,
                    geometry: builder.geometry.clone(),
                    target: 0,
                    submission: Some(Arc::new(Submission {
                        surface: surface.downgrade(),
                        wake: builder.wake.clone(),
                        recovery: Default::default(),
                    })),
                });
                with_states(&surface, |states| {
                    states.cached_state.get::<Pending>().pending().0 = pending;
                });
            }
        }
    }
}
