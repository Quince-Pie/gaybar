//! The shared Gaybar C solver handles point-to-pixel geometry, clipping,
//! lift, Core Animation capture alignment and optical parameters.
use std::ffi::c_void;
use std::ptr::{self, NonNull};

use smithay::backend::allocator::Fourcc;
use smithay::backend::renderer::gles::{GlesError, GlesRenderer, GlesTexture};
use smithay::backend::renderer::ImportMem;
use smithay::utils::{Physical, Point, Rectangle, Size};

use crate::protocols::gaybar::{budget::Lease, Material, Style};

pub type Rect = Rectangle<i32, Physical>;
pub type Pixel = Point<i32, Physical>;
pub type Extent = Size<i32, Physical>;

pub fn rect([x, y, x1, y1]: [i32; 4]) -> Rect {
    Rectangle::new((x, y).into(), (x1 - x, y1 - y).into())
}

#[derive(Debug, Default)]
#[repr(C)]
struct Info {
    footprint: [i32; 4],
    ink: [i32; 4],
    clusters: u32,
}

#[derive(Default)]
#[repr(C)]
pub struct Grid {
    pub crop: [i32; 4],
    pub step: i32,
    pub unorm: i32,
    pub clamp: i32,
    pub skip: i32,
    pub offset: [i32; 2],
    pub atlas: [i32; 2],
    pub levels: u32,
    pub half: u32,
    pub uv: [f32; 4],
    pub mips: [[f32; 4]; 16],
    pub optics: [[f32; 4]; 14],
}

#[derive(Default)]
#[repr(C)]
pub struct Cluster {
    pub bounds: [i32; 4],
    pub p: [[f32; 4]; 14],
    pub boxes: [[f32; 4]; 8],
    pub shapes: [[f32; 4]; 8],
}

const _: () = {
    assert!(size_of::<Style>() == 44);
    assert!(size_of::<Info>() == 36);
    assert!(size_of::<Grid>() == 552);
    assert!(size_of::<Cluster>() == 496);
};

#[link(name = "gaybar_glass", kind = "static")]
unsafe extern "C" {
    fn gb_live_plan_peak(count: usize) -> usize;
    fn gb_live_plan_new(
        info: *mut Info,
        w: u32,
        h: u32,
        scale: f64,
        style: *const Style,
        lenses: *const [f64; 5],
        count: usize,
        budget: usize,
        work: u64,
        retained: *mut usize,
    ) -> *mut c_void;
    fn gb_live_plan_free(plan: *mut c_void);
    fn gb_live_grid(plan: *const c_void, w: u32, h: u32, x: i32, y: i32, grid: *mut Grid) -> i32;
    fn gb_live_cluster(plan: *const c_void, index: u32, out: *mut Cluster);
    fn gb_live_field_bytes(
        plan: *const c_void,
        index: u32,
        crop: *const i32,
        elements: *mut usize,
    ) -> usize;
    fn gb_live_field(
        plan: *const c_void,
        index: u32,
        crop: *const i32,
        budget: usize,
        origin: *mut i32,
        size: *mut u32,
        pixels: *mut *mut u16,
        bytes: *mut usize,
    ) -> i32;
    fn gb_live_field_free(pixels: *mut u16, bytes: usize);
}

#[derive(Debug)]
pub struct Plan {
    raw: NonNull<c_void>,
    info: Info,
    _storage: Lease,
    pub material: Material,
    pub size: Extent,
    pub scale: f64,
    pub alpha: f32,
    // All instances use the same optical plan. A failed target marks
    // the next render as damaged even when no client committed.
    pub retry: std::cell::Cell<bool>,
}

impl Plan {
    pub fn new(material: Material, size: Extent, scale: f64, alpha: f32) -> Option<Self> {
        if size.w <= 0 || size.h <= 0 {
            return None;
        }
        if material.refused() {
            return None;
        }
        let mut info = Info::default();
        // SAFETY: pure size calculation. The shared C solver also checks
        // this bound before allocating any of its private scratch.
        let count = material.lenses().len();
        let peak = unsafe { gb_live_plan_peak(count) };
        let mut retained = 0;
        let mut storage = material
            .owner()
            .reserve(peak.checked_add(size_of::<Self>())?)?;
        // SAFETY: both pointers are valid for this call. The C plan copies
        // all the data it needs and owns its storage until Drop.
        let raw = unsafe {
            gb_live_plan_new(
                &mut info,
                size.w as u32,
                size.h as u32,
                scale,
                &material.style,
                material.lenses().as_ptr(),
                count,
                peak,
                material.owner().work,
                &mut retained,
            )
        };
        let raw = NonNull::new(raw)?;
        debug_assert!(retained <= peak);
        storage.resize(retained + size_of::<Self>());
        Some(Self {
            raw,
            info,
            _storage: storage,
            material,
            size,
            scale,
            alpha,
            retry: Default::default(),
        })
    }

    pub fn failed(&self) {
        self.retry.set(true);
        self.material.fail();
    }
    pub fn cluster_count(&self) -> usize {
        self.info.clusters as usize
    }
    pub fn footprint(&self) -> Rect {
        rect(self.info.footprint)
    }

    pub fn ink(&self) -> Rect {
        rect(self.info.ink)
    }

    pub fn grid(&self, output: Extent, origin: Pixel) -> Result<Option<Grid>, GlesError> {
        let mut grid = Grid::default();
        // SAFETY: self owns the plan throughout this synchronous call.
        let code = unsafe {
            gb_live_grid(
                self.raw.as_ptr(),
                output.w as u32,
                output.h as u32,
                origin.x,
                origin.y,
                &mut grid,
            )
        };
        match code {
            0 => Ok(Some(grid)),
            1 => Ok(None),
            _ => Err(GlesError::UnexpectedSize),
        }
    }

    pub fn clusters(&self) -> impl Iterator<Item = (u32, Cluster)> + '_ {
        (0..self.info.clusters).map(move |i| {
            let mut c = Cluster::default();
            // SAFETY: indices are restricted to the plan's cluster range.
            unsafe { gb_live_cluster(self.raw.as_ptr(), i, &mut c) };
            (i, c)
        })
    }

    pub fn field(
        &self,
        renderer: &mut GlesRenderer,
        index: u32,
        crop: Rect,
        work: &mut u64,
    ) -> Result<([i32; 2], GlesTexture, Lease), GlesError> {
        let mut size = [0; 2];
        let mut origin = [0; 2];
        let mut ptr = ptr::null_mut();
        let mut bytes = 0;
        let bounds = [
            crop.loc.x,
            crop.loc.y,
            crop.loc.x + crop.size.w,
            crop.loc.y + crop.size.h,
        ];
        if index >= self.info.clusters || !self.ink().contains_rect(crop) {
            return Err(GlesError::UnexpectedSize);
        }
        let mut elements = 0;
        // SAFETY: the crop has four coordinates, and the index was checked above.
        let allocation = unsafe {
            gb_live_field_bytes(self.raw.as_ptr(), index, bounds.as_ptr(), &mut elements)
        };
        if allocation == usize::MAX {
            return Err(GlesError::UnexpectedSize);
        }
        let cost = (allocation as u64 / 8)
            .checked_mul(elements as u64)
            .ok_or(GlesError::UnexpectedSize)?;
        *work = work.checked_sub(cost).ok_or(GlesError::UnexpectedSize)?;
        // The CPU field and its GL upload coexist until import completes.
        let mut storage = self
            .material
            .owner()
            .reserve(allocation.checked_mul(2).ok_or(GlesError::UnexpectedSize)?)
            .ok_or(GlesError::UnexpectedSize)?;
        // SAFETY: the plan and output arguments live through the call.
        // A successful call transfers exactly bytes initialized bytes.
        let code = unsafe {
            gb_live_field(
                self.raw.as_ptr(),
                index,
                bounds.as_ptr(),
                allocation,
                origin.as_mut_ptr(),
                size.as_mut_ptr(),
                &mut ptr,
                &mut bytes,
            )
        };
        if code != 0 {
            return Err(GlesError::UnexpectedSize);
        }
        let result = unsafe {
            let pixels = std::slice::from_raw_parts(ptr.cast::<u8>(), bytes);
            let result = renderer.import_memory(
                pixels,
                Fourcc::Abgr16161616f,
                (size[0] as i32, size[1] as i32).into(),
                false,
            );
            gb_live_field_free(ptr, bytes);
            result
        };
        storage.resize(allocation);
        Ok((origin, result?, storage))
    }
}

impl Drop for Plan {
    fn drop(&mut self) {
        // SAFETY: Plan is the sole owner of this allocation.
        unsafe { gb_live_plan_free(self.raw.as_ptr()) }
    }
}
