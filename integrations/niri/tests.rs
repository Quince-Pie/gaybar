use super::*;
use smithay::backend::renderer::damage::OutputDamageTracker;
use smithay::backend::renderer::element::{Element, Id};
use smithay::backend::renderer::utils::{CommitCounter, OpaqueRegions};
use smithay::utils::{Physical, Scale};

#[derive(Debug)]
struct Item {
    id: Id,
    bounds: Rect,
    lens: bool,
    commit: CommitCounter,
}

impl Item {
    fn new(x: i32, width: i32, lens: bool) -> Self {
        Self {
            id: Id::new(),
            bounds: Rectangle::new((x, 0).into(), (width, 50).into()),
            lens,
            commit: CommitCounter::default(),
        }
    }
}

impl Element for Item {
    fn id(&self) -> &Id {
        &self.id
    }
    fn current_commit(&self) -> CommitCounter {
        self.commit
    }
    fn src(&self) -> Rectangle<f64, Buffer> {
        Rectangle::from_size((self.bounds.size.w as f64, self.bounds.size.h as f64).into())
    }
    fn geometry(&self, _: Scale<f64>) -> Rect {
        self.bounds
    }
    fn is_framebuffer_effect(&self) -> bool {
        self.lens
    }
    fn opaque_regions(&self, _: Scale<f64>) -> OpaqueRegions<i32, Physical> {
        if self.lens {
            OpaqueRegions::default()
        } else {
            OpaqueRegions::from_slice(&[Rectangle::from_size(self.bounds.size)])
        }
    }
}

#[test]
fn transitive_damage_and_reuse() {
    let mut tracker = OutputDamageTracker::new((640, 480), 1., Transform::Normal);
    let mut items = [
        Item::new(50, 100, true),
        Item::new(120, 110, true),
        Item::new(200, 110, true),
        Item::new(400, 100, true),
        Item::new(270, 20, false),
        Item::new(530, 10, false),
    ];
    let mut captures = |scene: &[Item]| {
        let (_, states) = tracker.damage_output(1, scene).unwrap();
        scene[..4]
            .iter()
            .map(|i| {
                states
                    .element_render_state(i.id.clone())
                    .unwrap()
                    .needs_capture
            })
            .collect::<Vec<_>>()
    };
    assert_eq!(captures(&items), [true; 4]);
    assert_eq!(captures(&items), [false; 4]);
    items[4].commit.increment();
    assert_eq!(captures(&items), [true, true, true, false]);
    items[5].commit.increment();
    assert_eq!(captures(&items), [false; 4]);
    // A material change affects higher lenses only.
    items[1].commit.increment();
    assert_eq!(captures(&items), [true, true, false, false]);
    items[0].bounds.loc.x += 4;
    assert_eq!(captures(&items), [true, false, false, false]);
}

#[test]
fn sampling_behind_an_opaque_foreground() {
    let mut tracker = OutputDamageTracker::new((640, 480), 1., Transform::Normal);
    let mut items = [
        Item::new(90, 120, false),
        Item::new(10, 150, true),
        Item::new(120, 10, false),
        Item::new(120, 10, false),
        Item::new(180, 10, false),
    ];
    let (_, states) = tracker.damage_output(1, &items).unwrap();
    // The lens sees the first patch hidden from the viewer. The patch
    // beneath that one is still obscured. So is the patch beyond the lens.
    assert!(states.element_was_presented(items[2].id.clone()));
    assert!(!states.element_was_presented(items[3].id.clone()));
    assert!(!states.element_was_presented(items[4].id.clone()));
    tracker.damage_output(1, &items).unwrap();
    items[2].commit.increment();
    let (_, states) = tracker.damage_output(1, &items).unwrap();
    assert!(
        states
            .element_render_state(items[1].id.clone())
            .unwrap()
            .needs_capture
    );
    items[0].bounds = items[1].bounds;
    let (_, states) = tracker.damage_output(1, &items).unwrap();
    assert!(!states.element_was_presented(items[1].id.clone()));
    assert!(!states.element_was_presented(items[2].id.clone()));
}

fn fixture() -> Rc<Plan> {
    let style = gaybar::Style {
        kind: 2,
        hover: 0,
        press: 0,
        flags: 0,
        tint: 0.4,
        spacing: 0.,
        press_x: 0.,
        press_y: 0.,
        lift: 0.,
        glow: 0.,
        spread: 0.,
    };
    let material = gaybar::Material::fixture(style, vec![[0., 0., 137., 67., 11.]]);
    Rc::new(Plan::new(material, (137, 67).into(), 1., 1.).unwrap())
}

#[test]
fn sampled_footprint_bounds_the_aligned_crop() {
    let plan = fixture();
    let size = (333, 197).into();
    let mut bounds = plan.footprint();
    assert!(bounds.size.w > plan.size.w && bounds.size.h > plan.size.h);
    for x in [-50, 0, 55, 190, 240] {
        for y in [-7, 0, 13, 120, 150] {
            let p = (x, y).into();
            let grid = plan.grid(size, p).unwrap().unwrap();
            let [l, b, r, t] = grid.crop.map(|coord| coord * grid.step);
            bounds.loc = plan.footprint().loc + p;
            let crop = rect([l, size.h - t, r, size.h - b]);
            assert!(bounds.contains_rect(crop));
            assert!(Rect::from_size(size).contains_rect(crop));
        }
    }
}

// Winit forces a vertical flip. Exercise actual framebuffer attachments
// for all output orientations, with an asymmetric source and clipped lens.
#[test]
fn egl_live_glass_transforms() {
    use crate::render_helpers::{copy_framebuffer, create_texture};
    use smithay::backend::renderer::{Bind, ExportMem, ImportMem};
    let mut backend = crate::backend::headless::Headless::new();
    backend.add_renderer().unwrap();
    backend
        .with_primary_renderer(|renderer| {
            assert!(supported(renderer));
            let plan = fixture();
            let size: plan::Extent = (249, 181).into();
            let area = Rect::from_size(size);
            let format = Fourcc::Abgr8888;
            let pixels: Vec<_> = (0..size.h)
                .flat_map(|y| {
                    (0..size.w).flat_map(move |x| {
                        [
                            (x * 3 + y) as u8,
                            (y * 7 + x) as u8,
                            ((x / 9 % 2) * 255) as u8,
                            255,
                        ]
                    })
                })
                .collect();
            let scene = renderer
                .import_memory(&pixels, format, (size.w, size.h).into(), false)
                .unwrap();
            let mut expected = Vec::new();
            for transform in [
                Transform::Normal,
                Transform::_90,
                Transform::_180,
                Transform::_270,
                Transform::Flipped,
                Transform::Flipped90,
                Transform::Flipped180,
                Transform::Flipped270,
            ] {
                let output = transform.transform_size(size);
                let mut result = create_texture(renderer, output, format).unwrap();
                let mut target = renderer.bind(&mut result).unwrap();
                let mut frame = renderer.render(&mut target, output, transform).unwrap();
                frame
                    .render_texture_from_to(
                        &scene,
                        Rectangle::from_size(scene.size().to_f64()),
                        area,
                        &[area],
                        &[],
                        Transform::Normal,
                        1.,
                        None,
                        &[],
                    )
                    .unwrap();
                let mut dst = plan.footprint();
                dst.loc += Pixel::from((-8, 19));
                let src = Rectangle::from_size(
                    dst.size
                        .to_logical(1)
                        .to_buffer(1, Transform::Normal)
                        .to_f64(),
                );
                let cache = UserDataMap::new();
                capture_inner(&plan, &mut frame, src, dst, &cache).unwrap();
                draw(
                    &plan,
                    &mut frame,
                    dst,
                    &[Rectangle::from_size(dst.size)],
                    &cache,
                )
                .unwrap();
                let _ = frame.finish().unwrap();
                let mapping = copy_framebuffer(renderer, &target, format).unwrap();
                let read = renderer.map_texture(&mapping).unwrap();
                let mut normalized = Vec::with_capacity(pixels.len());
                for y in 0..size.h {
                    for x in 0..size.w {
                        let p = transform
                            .transform_rect_in(Rect::new((x, y).into(), (1, 1).into()), &size)
                            .loc;
                        let i = ((p.y * output.w + p.x) * 4) as usize;
                        normalized.extend_from_slice(&read[i..i + 4]);
                    }
                }
                if transform == Transform::Normal {
                    assert!(
                        normalized
                            .iter()
                            .zip(&pixels)
                            .filter(|(a, b)| a != b)
                            .count()
                            > 10000
                    );
                    assert_eq!(
                        normalized[normalized.len() - 128..],
                        pixels[pixels.len() - 128..]
                    );
                    expected = normalized;
                } else {
                    let error = normalized
                        .iter()
                        .zip(&expected)
                        .map(|(a, b)| a.abs_diff(*b))
                        .max()
                        .unwrap();
                    assert!(error <= 1, "{transform:?} has peak error {error}");
                }
            }
        })
        .unwrap();
}

#[test]
fn tiny_blurred_capture_fills_the_padded_base() {
    let mut material = fixture().material.clone();
    material.style.kind = 7;
    material = gaybar::Material::fixture(material.style, vec![[0., 0., 2., 2., 0.]]);
    let plan = Plan::new(material, (2, 2).into(), 1., 1.).unwrap();
    let grid = plan.grid((2, 2).into(), (0, 0).into()).unwrap().unwrap();
    assert_eq!(grid.levels, 1);
    assert_eq!(grid.skip, 0);
    assert_eq!(grid.crop, [0, 0, 1, 1]);
    assert_eq!(grid.atlas, [64, 64]);
}

thread_local! {
    static FAILURES: std::cell::Cell<usize> = const { std::cell::Cell::new(0) };
}

pub(super) fn fail_capture() -> bool {
    let n = FAILURES.get();
    FAILURES.set(n.saturating_sub(1));
    n != 0
}

#[test]
fn egl_live_glass_recovers_without_client_damage() {
    use crate::render_helpers::{copy_framebuffer, create_texture};
    use smithay::backend::renderer::{Bind, ExportMem};
    let mut backend = crate::backend::headless::Headless::new();
    backend.add_renderer().unwrap();
    backend
        .with_primary_renderer(|renderer| {
            assert!(supported(renderer));
            let plan = fixture();
            let mut surface = Surface {
                context: renderer.context_id(),
                plan: plan.clone(),
                effect: FramebufferEffect::new(),
            };
            let size: plan::Extent = (400, 214).into();
            let format = Fourcc::Abgr8888;
            let mut result = create_texture(renderer, size, format).unwrap();
            let mut tracker = OutputDamageTracker::new(size, 1., Transform::Normal);
            let mut target = renderer.bind(&mut result).unwrap();
            let mut bounds = plan.footprint();
            bounds.loc += Pixel::from((48, 51));
            let mut render = |failures: usize, color: f32| {
                FAILURES.set(failures);
                let params = RenderParams {
                    geometry: bounds.to_f64().to_logical(1.),
                    scale: 1.,
                    clip: None,
                    subregion: None,
                };
                let lens = surface.next(renderer, None, params);
                let id = lens.id().clone();
                let frame = tracker
                    .render_output(renderer, &mut target, 0, &[lens], [color, 0., 0., 1.])
                    .unwrap();
                let capture = frame.states.element_render_state(id).unwrap().needs_capture;
                let map = copy_framebuffer(renderer, &target, format).unwrap();
                let bytes = renderer.map_texture(&map).unwrap();
                let pos = (100 * size.w + 104) as usize * 4;
                (capture, bytes[pos..pos + 4].to_vec())
            };
            // A transient fault is retried with the original scene still bound.
            let (capture, first) = render(1, 1.);
            assert!(capture && first != [255, 0, 0, 255] && !plan.retry.get());
            // Two failures discard the old red-tinted cache and leave the
            // untouched black backdrop. A repaint with no new damage retries.
            let (capture, black) = render(2, 0.);
            assert!(capture && black == [0, 0, 0, 255] && plan.retry.get());
            let (capture, recovered) = render(0, 0.);
            assert!(capture && recovered != black && recovered != first);
            let (capture, reused) = render(0, 0.);
            assert!(!capture && reused == recovered && !plan.retry.get());
        })
        .unwrap();
}

#[test]
fn egl_capture_follows_the_current_attachment() {
    use crate::render_helpers::create_texture;
    use smithay::backend::renderer::Bind;
    let mut backend = crate::backend::headless::Headless::new();
    backend.add_renderer().unwrap();
    backend
        .with_primary_renderer(|renderer| {
            assert!(supported(renderer));
            let plan = fixture();
            let cache = UserDataMap::new();
            let size = plan.size;
            let dst = plan.footprint();
            let src = Rectangle::from_size(
                dst.size
                    .to_logical(1)
                    .to_buffer(1, Transform::Normal)
                    .to_f64(),
            );
            for format in [Fourcc::Abgr8888, Fourcc::Abgr2101010, Fourcc::Abgr8888] {
                let mut result = create_texture(renderer, size, format).unwrap();
                let mut target = renderer.bind(&mut result).unwrap();
                let mut frame = renderer
                    .render(&mut target, size, Transform::Normal)
                    .unwrap();
                frame
                    .clear([0.3, 0.45, 0.6, 1.].into(), &[Rect::from_size(size)])
                    .unwrap();
                capture_inner(&plan, &mut frame, src, dst, &cache).unwrap();
                let images = cache.get::<RefCell<Images>>().unwrap().borrow();
                assert_eq!(images.raw.0.as_ref().unwrap().0, format);
                assert!(images.visible.is_some());
                let _ = frame.finish().unwrap();
            }
        })
        .unwrap();
}

#[test]
fn coalesce_retry_then_dismiss_only_current_material() {
    use gaybar::{Action, Recovery};
    let retry = Recovery::default();
    assert_eq!(retry.dispatch(), Action::None);
    assert!(retry.fail());
    assert!(!retry.fail());
    assert_eq!(retry.dispatch(), Action::Retry);
    retry.recovered();
    assert_eq!(retry.dispatch(), Action::None);
    assert!(retry.fail());
    assert_eq!(retry.dispatch(), Action::Retry);
    assert!(retry.fail());
    assert!(!retry.fail());
    assert_eq!(retry.dispatch(), Action::Dismiss);
}

#[test]
fn reservation_failure_is_distinct_from_empty_coverage() {
    let style = fixture().material.style;
    let material = gaybar::Material::fixture(style, vec![[600., 500., 10., 10., 4.]]);
    let size = (100, 100).into();
    let plan = Plan::new(material.clone(), size, 1., 1.).unwrap();
    assert_eq!(plan.cluster_count(), 0);
    let held = material.owner().reserve((256 << 20) - 8192).unwrap();
    let mut leases = Vec::new();
    while let Some(l) = material.owner().reserve(128) {
        leases.push(l);
    }
    assert!(Plan::new(material.clone(), size, 1., 1.).is_none());
    drop(held);
    drop(leases);
    assert!(Plan::new(material, size, 1., 1.).is_some());
}
