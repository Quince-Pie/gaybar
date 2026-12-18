//! Test-only replay of the same synthetic inputs as glass_fixture.h.
//! Only the integration test may download a texture. Production code
//! never exports a framebuffer to the Wayland client.
use super::*;
use crate::render_helpers::create_texture;
use smithay::backend::renderer::{Bind, ExportMem, ImportMem};
use std::fs;
use std::path::PathBuf;

#[derive(serde::Deserialize)]
struct Scene {
    kind: u32,
    tint: f32,
    mode: u32,
    gap: i32,
    radius: f64,
    scale: f64,
    pattern: u32,
    width: f64,
    height: f64,
    canvas: f64,
    dx: f64,
    dy: f64,
    fx: f64,
    fy: f64,
}

impl Scene {
    fn plan(&self, size: plan::Extent, settled: bool) -> Rc<Plan> {
        let x = 160. - self.width / 2. + self.dx;
        let y = (self.canvas - self.height) / 2. + self.dy;
        let pixel = 1. / self.scale;
        let extent = |v: f64| ((v + 0.5 * pixel) / pixel).floor() * pixel;
        let fixed = |v: f64| (v * 256.).round_ties_even() / 256.;
        let lenses = if self.gap >= 0 {
            let gap = self.gap as f64 / 2.;
            vec![
                [80. - gap, 14., 80., 40., self.radius],
                [160. + gap, 14., 80., 40., self.radius],
            ]
        } else if self.mode != 0 {
            let (w, h) = (extent(self.width), extent(self.height));
            vec![[x, y, w, h, w.min(h) / 2.].map(fixed)]
        } else {
            vec![[x, y, self.width, self.height, self.radius].map(fixed)]
        };
        let flags = u32::from(self.mode >= 2)
            | (u32::from(settled || self.gap >= 0) << 1)
            | (((size.h & 1) as u32) << 2);
        let held = if self.mode == 3 { 1. } else { 0. };
        let style = gaybar::Style {
            kind: self.kind,
            hover: u32::from(self.mode > 0),
            press: u32::from(self.mode >= 2),
            flags,
            tint: (self.tint * 65536.).round() / 65536.,
            spacing: 30.,
            press_x: fixed(x + self.width * self.fx) as f32,
            press_y: fixed(y + self.height * self.fy) as f32,
            lift: held,
            glow: held,
            spread: held,
        };
        Rc::new(
            Plan::new(
                gaybar::Material::fixture(style, lenses),
                size,
                self.scale,
                1.,
            )
            .unwrap(),
        )
    }
}

#[test]
#[ignore = "requires the AppKit capture directory and a surfaceless EGL renderer"]
fn egl_replay() {
    let out = PathBuf::from(std::env::var_os("GAYBAR_GLASS_FRAMES").unwrap());
    let source = out.parent().unwrap();
    let manifest: Vec<Scene> =
        serde_json::from_slice(&fs::read(source.join("manifest.json")).unwrap()).unwrap();
    let mut backend = crate::backend::headless::Headless::new();
    backend.add_renderer().unwrap();
    backend
        .with_primary_renderer(|renderer| {
            assert!(supported(renderer));
            let format = Fourcc::Abgr8888;
            for (i, t) in manifest.iter().enumerate() {
                let (w, h) = ((320. * t.scale) as i32, (t.canvas * t.scale) as i32);
                let size = (w, h).into();
                let pixels =
                    fs::read(source.join(format!("wall-{w}-{h}-{}.rgba", t.pattern))).unwrap();
                assert_eq!(pixels.len(), (w * h * 4) as usize);
                let scene = renderer
                    .import_memory(&pixels, format, (w, h).into(), false)
                    .unwrap();
                let mut output = create_texture(renderer, size, format).unwrap();
                for settled in [false, true] {
                    let cache = UserDataMap::new();
                    let plan = t.plan(size, settled);
                    {
                        let mut target = renderer.bind(&mut output).unwrap();
                        let mut frame = renderer
                            .render(&mut target, size, Transform::Normal)
                            .unwrap();
                        let area = Rect::from_size(size);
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
                        let dst = plan.footprint();
                        let src = Rectangle::from_size(
                            dst.size
                                .to_f64()
                                .to_logical(t.scale)
                                .to_buffer(1., Transform::Normal),
                        );
                        capture_inner(&plan, &mut frame, src, dst, &cache).unwrap();
                        let _ = frame.finish().unwrap();
                    }
                    let images = cache.get::<RefCell<Images>>().unwrap().borrow();
                    let lens = images.lens.texture();
                    let mapping = renderer
                        .copy_texture(lens, Rectangle::from_size(lens.size()), format)
                        .unwrap();
                    let data = renderer.map_texture(&mapping).unwrap();
                    let crop = images.visible.unwrap();
                    let stride = crop.size.w as usize * 4;
                    let mut bgra = vec![0; pixels.len()];
                    for (y, row) in data.chunks_exact(stride).enumerate() {
                        let base =
                            ((crop.loc.y as usize + y) * w as usize + crop.loc.x as usize) * 4;
                        let target = &mut bgra[base..base + stride];
                        target.copy_from_slice(row);
                        for pixel in target.chunks_exact_mut(4) {
                            pixel.swap(0, 2);
                        }
                    }
                    let prefix = if settled { "niri" } else { "niri-early" };
                    fs::write(out.join(format!("{prefix}-{i}.bgra")), bgra).unwrap();
                }
            }
        })
        .unwrap();
}
