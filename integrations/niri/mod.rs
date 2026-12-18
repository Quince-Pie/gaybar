//! A framebuffer effect between a layer popup's foreground and the
//! unmodified scene below. Smithay supplies one cache per target and id.
mod foreground;
mod passes;
mod plan;
use crate::protocols::gaybar::budget::Lease;
pub use foreground::Foreground;
use smithay::backend::renderer::{buffer_dimensions, utils::RendererSurfaceStateUserData};

use std::cell::RefCell;
use std::rc::Rc;

use smithay::backend::allocator::Fourcc;
use smithay::backend::renderer::gles::{GlesError, GlesFrame, GlesRenderer, GlesTexture};
use smithay::backend::renderer::{ContextId, Frame, FrameContext, Offscreen, Renderer, Texture};
use smithay::utils::user_data::UserDataMap;
use smithay::utils::{Buffer, Logical, Point, Rectangle, Transform};
use smithay::wayland::compositor::with_states;
use wayland_server::protocol::wl_surface::WlSurface;

use super::background_effect::RenderParams;
use super::framebuffer_effect::{FramebufferEffect, FramebufferEffectElement};
use crate::protocols::gaybar;
use crate::utils::surface_geo;
use passes::Programs;
pub use plan::Plan;
use plan::{rect, Cluster, Pixel, Rect};

/// Do not advertise a protocol which would leave the popup foreground
/// without its background. Check both the shader dialect and attachment
/// support on the primary GPU before Wayland clients can bind the global.
pub fn supported(renderer: &mut GlesRenderer) -> bool {
    if let Err(err) = Programs::probe(renderer) {
        warn!("live popup glass unavailable on the primary renderer: {err:?}");
        return false;
    }
    true
}

// Each policy has an independent identity, recovery state and retained plan.
// Smithay owns the image cache per output and per render target.
use crate::render_helpers::RenderTarget;
type Surfaces = RefCell<[Option<Surface>; RenderTarget::COUNT]>;

struct Surface {
    context: ContextId<GlesTexture>,
    effect: FramebufferEffect,
    plan: Rc<Plan>,
}

impl Surface {
    fn next(
        &mut self,
        renderer: &GlesRenderer,
        ns: Option<usize>,
        params: RenderParams,
    ) -> FramebufferEffectElement {
        // Decide before damage tracking. Buffer-age invalidation alone
        // cannot make Smithay recapture an unchanged framebuffer effect.
        if self.plan.retry.take() || self.context != renderer.context_id() {
            self.context = renderer.context_id();
            self.effect.damage();
        }
        let mut effect = self.effect.render(ns, params, None, 0., 1.);
        effect.glass = Some(self.plan.clone());
        effect
    }
}

pub fn element(
    renderer: &GlesRenderer,
    target: RenderTarget,
    ns: Option<usize>,
    surface: &WlSurface,
    location: Point<f64, Logical>,
    scale: f64,
    zoom: f64,
    alpha: f32,
) -> Result<Option<(Rc<Plan>, FramebufferEffectElement)>, ()> {
    with_states(surface, |states| {
        let Some(mut material) = gaybar::current(states) else {
            if let Some(cell) = states.data_map.get::<Surfaces>() {
                *cell.borrow_mut() = Default::default();
            }
            return Ok(None);
        };
        material.target = target as usize;
        let cell = states.data_map.get_or_insert(Surfaces::default);
        let mut targets = cell.borrow_mut();
        let cache = &mut targets[material.target];
        let Some(surface) = surface_geo(states) else {
            return Ok(None);
        };
        // Buffer extent is independent of surface size with wp_viewporter.
        let raster_h = states
            .data_map
            .get::<RendererSurfaceStateUserData>()
            .and_then(|d| {
                let data = d.lock().unwrap();
                let dimensions = buffer_dimensions(data.buffer()?)?;
                Some(data.buffer_transform().transform_size(dimensions).h)
            });
        let Some(raster_h) = raster_h else {
            material.fail();
            return Err(());
        };
        material.style.flags |= ((raster_h as u32) & 1) << 2;
        // Bottom/background layer popups follow the workspace overview.
        // Match Smithay's two rounding steps for the foreground, then
        // express our device-pixel footprint in pre-zoom logical units.
        let full: plan::Extent = surface.size.to_f64().to_physical_precise_round(scale);
        let size = full.to_f64().upscale(zoom).to_i32_round();
        let density = scale * zoom;
        if cache.as_ref().is_none_or(|s| {
            s.plan.material != material
                || s.plan.size != size
                || s.plan.scale != density
                || s.plan.alpha != alpha
        }) {
            let Some(plan) = Plan::new(material.clone(), size, density, alpha) else {
                cache.take();
                material.fail();
                return Err(());
            };
            if plan.cluster_count() == 0 {
                cache.take();
                return Ok(None);
            }
            let plan = Rc::new(plan);
            if let Some(s) = cache.as_mut() {
                s.plan = plan;
                s.effect.damage();
            } else {
                *cache = Some(Surface {
                    context: renderer.context_id(),
                    effect: FramebufferEffect::new(),
                    plan,
                });
            }
        }
        let s = cache.as_mut().ok_or(())?;
        let mut bounds = s.plan.footprint();
        let at: Pixel = (location + surface.loc.to_f64()).to_physical_precise_round(scale);
        let offset = at.to_f64().upscale(zoom).to_i32_round::<i32>();
        let translate = |x: i32, d: i32, length: i32| {
            x.checked_add(d).filter(|v| v.checked_add(length).is_some())
        };
        let (Some(x), Some(y)) = (
            translate(bounds.loc.x, offset.x, bounds.size.w),
            translate(bounds.loc.y, offset.y, bounds.size.h),
        ) else {
            material.fail();
            return Err(());
        };
        bounds.loc = (x, y).into();
        let params = RenderParams {
            geometry: bounds.to_f64().to_logical(density),
            scale,
            subregion: None,
            clip: None,
        };
        Ok(Some((s.plan.clone(), s.next(renderer, ns, params))))
    })
}

#[derive(Default)]
struct Image(Option<(Fourcc, GlesTexture, Lease)>);

impl Image {
    fn allocate(
        &mut self,
        renderer: &mut GlesRenderer,
        plan: &Plan,
        max_side: i32,
        w: i32,
        h: i32,
        format: Fourcc,
    ) -> Result<(), GlesError> {
        if !(1..=max_side).contains(&w) || !(1..=max_side).contains(&h) {
            return Err(GlesError::UnexpectedSize);
        }
        let size = (w, h).into();
        if !self.0.as_ref().is_some_and(|(f, t, lease)| {
            *f == format
                && t.size() == size
                && std::sync::Arc::ptr_eq(lease.owner(), plan.material.owner())
        }) {
            // Queue the obsolete texture for deletion before requesting
            // its replacement. A failed allocation must not pin both.
            self.0 = None;
            let texel = if format == Fourcc::Abgr16161616f {
                8
            } else {
                4
            };
            let bytes = (w as usize)
                .checked_mul(h as usize)
                .and_then(|n| n.checked_mul(texel))
                .ok_or(GlesError::UnexpectedSize)?;
            let lease = plan
                .material
                .owner()
                .reserve(bytes)
                .ok_or(GlesError::UnexpectedSize)?;
            self.0 = Some((format, renderer.create_buffer(format, size)?, lease));
        }
        Ok(())
    }

    fn texture(&self) -> &GlesTexture {
        &self.0.as_ref().unwrap().1
    }

    fn id(&self) -> u32 {
        self.texture().tex_id()
    }
}

struct Layer {
    crop: Rect,
    uniforms: Cluster,
    field: Option<(GlesTexture, Lease)>,
}

#[derive(Default)]
struct Images {
    context: Option<ContextId<GlesTexture>>,
    raw: Image,
    reduced: Image,
    boxes: Image,
    atlas: Image,
    lens: Image,
    clusters: Vec<Layer>,
    storage: Option<Lease>,
    prepared: Option<(Rc<Plan>, Rect)>,
    visible: Option<Rect>,
    damage: Vec<Rect>,
    damage_storage: Option<Lease>,
}

impl Images {
    fn prepare(
        &mut self,
        renderer: &mut GlesRenderer,
        plan: &Rc<Plan>,
        ink: Rect,
    ) -> Result<(), GlesError> {
        if self
            .prepared
            .as_ref()
            .is_some_and(|(p, r)| Rc::ptr_eq(p, plan) && *r == ink)
        {
            return Ok(());
        }
        self.prepared = None;
        self.clusters.clear();
        let count = plan.cluster_count();
        if count > self.clusters.capacity() {
            self.clusters = Vec::new();
            self.storage = None;
            let bytes = count
                .checked_mul(size_of::<Layer>())
                .ok_or(GlesError::UnexpectedSize)?;
            self.storage = Some(
                plan.material
                    .owner()
                    .reserve(bytes)
                    .ok_or(GlesError::UnexpectedSize)?,
            );
            self.clusters
                .try_reserve_exact(count)
                .map_err(|_| GlesError::UnexpectedSize)?;
        }
        let mut work = plan.material.owner().work;
        for (i, mut c) in plan.clusters() {
            let Some(crop) = rect(c.bounds).intersection(ink) else {
                continue;
            };
            let field = if c.p[0][1] != 0. {
                let (offset, texture, lease) = plan.field(renderer, i, crop, &mut work)?;
                c.p[4][0] = offset[0] as f32;
                c.p[4][1] = offset[1] as f32;
                Some((texture, lease))
            } else {
                None
            };
            self.clusters.push(Layer {
                crop,
                uniforms: c,
                field,
            });
        }
        self.prepared = Some((plan.clone(), ink));
        Ok(())
    }
}

pub fn capture(
    plan: &Rc<Plan>,
    frame: &mut GlesFrame<'_, '_>,
    src: Rectangle<f64, Buffer>,
    dst: Rect,
    cache: &UserDataMap,
) -> Result<(), GlesError> {
    // The current frame still contains the complete source. After a
    // transient allocation failure release the workspace and try once
    // more here. A persistent failure invalidates the next render.
    for attempt in 0..2 {
        match capture_inner(plan, frame, src, dst, cache) {
            Ok(()) => break,
            Err(err) => {
                if let Some(cell) = cache.get::<RefCell<Images>>() {
                    *cell.borrow_mut() = Images::default();
                }
                if attempt != 0 || frame.renderer().as_mut().cleanup_texture_cache().is_err() {
                    plan.failed();
                    error!("failed to render live popup glass: {err:?}");
                    break;
                }
            }
        }
    }
    Ok(())
}

fn capture_inner(
    plan: &Rc<Plan>,
    frame: &mut GlesFrame<'_, '_>,
    src: Rectangle<f64, Buffer>,
    dst: Rect,
    cache: &UserDataMap,
) -> Result<(), GlesError> {
    let mut images = cache
        .get_or_insert(|| RefCell::new(Images::default()))
        .borrow_mut();
    let images = &mut *images;
    images.visible = None;
    #[cfg(test)]
    if tests::fail_capture() {
        return Err(GlesError::FramebufferBindingError);
    }

    let output = frame.output_size();
    let transform = frame.transformation();
    let Some(area) = dst.intersection(Rectangle::from_size(output)) else {
        return Ok(());
    };
    let mut origin = dst.loc - plan.footprint().loc;
    origin.x -= (src.loc.x * plan.scale).round() as i32;
    origin.y -= (src.loc.y * plan.scale).round() as i32;
    let mut ink = plan.ink();
    ink.loc += origin;
    let Some(visible) = ink.intersection(area) else {
        return Ok(());
    };
    let ink = Rect::new(visible.loc - origin, visible.size);
    let grid = plan
        .grid(output, origin)?
        .ok_or(GlesError::UnexpectedSize)?;
    let source = transform.transform_rect_in(area, &output);
    // Map centers of texels, not corners, to avoid a one-pixel shift
    // when one or both axes run in the negative direction.
    let texel = |x, y| {
        transform
            .transform_rect_in(Rect::new((x, y).into(), (1, 1).into()), &output)
            .loc
            - source.loc
    };
    let start = texel(0, 0);
    let dx = texel(1, 0) - start;
    let dy = texel(0, 1) - start;
    let axes = [dx.x, dx.y, dy.x, dy.y];
    let [x, y, end_x, end_y] = grid.crop;
    let lower_left = (x * grid.step, output.h - y * grid.step - 1).into();

    // Query the active draw attachment before acquiring the renderer.
    // A 10-bit output can contain interpolated values that RGBA8 would
    // quantize during the blit. Keep those bits through capture.
    let source_format = frame.with_context(|gl| unsafe {
        use smithay::backend::renderer::gles::ffi;
        let mut bits = [0; 3];
        for (i, key) in [ffi::RED_BITS, ffi::GREEN_BITS, ffi::BLUE_BITS]
            .into_iter()
            .enumerate()
        {
            gl.GetIntegerv(key, &mut bits[i]);
        }
        // This profile requires encoded SDR. Never treat floating point
        // render targets or lower precision attachments as 8-bit buffers.
        match bits {
            [10, 10, 10] => Ok(Fourcc::Abgr2101010),
            [8, 8, 8] => Ok(Fourcc::Abgr8888),
            _ => Err(GlesError::UnsupportedPixelLayout),
        }
    })??;
    let programs = {
        let mut guard = frame.renderer();
        let renderer = guard.as_mut();
        let context = renderer.context_id();
        if images.context.as_ref() != Some(&context) {
            *images = Images {
                context: Some(context),
                ..Default::default()
            };
        }
        let programs = Programs::get(renderer)?;
        let max = programs.max_side;
        let byte = Fourcc::Abgr8888;
        let half = Fourcc::Abgr16161616f;
        images.raw.allocate(
            renderer,
            plan,
            max,
            source.size.w,
            source.size.h,
            source_format,
        )?;
        images
            .lens
            .allocate(renderer, plan, max, ink.size.w, ink.size.h, byte)?;
        let format = if grid.half != 0 { half } else { byte };
        images
            .atlas
            .allocate(renderer, plan, max, grid.atlas[0], grid.atlas[1], format)?;
        if grid.levels > 1 || grid.skip != 0 {
            images
                .reduced
                .allocate(renderer, plan, max, end_x - x, end_y - y, half)?;
            let mip = grid.mips[1 - grid.skip as usize];
            images.boxes.allocate(
                renderer,
                plan,
                max,
                mip[0] as i32 + 4,
                mip[1] as i32 + 4,
                half,
            )?;
        } else {
            images.reduced = Image::default();
            images.boxes = Image::default();
        }
        images.prepare(renderer, plan, ink)?;
        for layer in &mut images.clusters {
            layer.uniforms.p[0][3] = (grid.levels - 1) as f32;
            layer.uniforms.p[2] = grid.uv;
        }
        programs
    };

    // Dropping the renderer guard rebinds the active frame. The nested
    // draws restore that target before Smithay composites the cached lens.
    frame.with_context(|gl| unsafe {
        programs.render(
            gl, images, &grid, source, start, axes, lower_left, origin, ink,
        )
    })??;
    images.visible = Some(visible);
    Ok(())
}

pub fn draw(
    plan: &Plan,
    frame: &mut GlesFrame<'_, '_>,
    dst: Rect,
    damage: &[Rect],
    cache: &UserDataMap,
) -> Result<(), GlesError> {
    let Some(cell) = cache.get::<RefCell<Images>>() else {
        plan.failed();
        return Ok(());
    };
    let mut images = cell.borrow_mut();
    let images = &mut *images;
    let Some(visible) = images.visible else {
        return Ok(());
    };
    if images.context.as_ref() != Some(&frame.context_id())
        || !images
            .prepared
            .as_ref()
            .is_some_and(|(current, _)| std::ptr::eq(current.as_ref(), plan))
    {
        plan.failed();
        return Ok(());
    }
    images.damage.clear();
    if images.damage.capacity() < damage.len() {
        images.damage = Vec::new();
        images.damage_storage = None;
        let Some(lease) = plan.material.owner().reserve(size_of_val(damage)) else {
            plan.failed();
            return Ok(());
        };
        if images.damage.try_reserve_exact(damage.len()).is_err() {
            plan.failed();
            return Ok(());
        }
        images.damage_storage = Some(lease);
    }
    let offset = visible.loc - dst.loc;
    let clip = Rect::new(offset, visible.size);
    images.damage.extend(damage.iter().filter_map(|d| {
        let mut d = d.intersection(clip)?;
        d.loc -= offset;
        Some(d)
    }));
    if images.damage.is_empty() {
        return Ok(());
    }
    let t = images.lens.texture();
    if let Err(err) = frame.render_texture_from_to(
        t,
        Rectangle::from_size(t.size().to_f64()),
        visible,
        &images.damage,
        &[],
        Transform::Normal,
        plan.alpha,
        None,
        &[],
    ) {
        plan.failed();
        warn!("live glass composite rejected: {err:?}");
    } else {
        // Capturing successfully is insufficient. Only the completed draw
        // on this submission and target can end its recovery sequence.
        plan.material.recovered();
    }
    Ok(())
}

#[cfg(test)]
mod tests;

#[cfg(test)]
mod replay;
