//! GLES 3 passes within a current Smithay frame. All sources and targets
//! are distinct at each draw. No GL object outlives its owning context.
use super::plan::{Grid, Pixel, Rect};
use super::Images;
use gl::Gles2;
use smithay::backend::allocator::Fourcc;
use smithay::backend::renderer::gles::{ffi as gl, link_program, GlesError, GlesRenderer};
use smithay::backend::renderer::gles::{Capability, GlesTexture};
use smithay::backend::renderer::Offscreen;

#[derive(Clone, Copy)]
struct Program {
    id: u32,
    origin: i32,
    axes: i32,
    offset: i32,
    popup: i32,
    lower_left: i32,
    factor: i32,
    unorm: i32,
    src_rect: i32,
    dst_size: i32,
    mode: i32,
    copy_base: i32,
    optics: i32,
    control: i32,
    boxes: i32,
    shapes: i32,
    mips: i32,
}

unsafe fn supports_precise(gl: &Gles2) -> bool {
    let (mut major, mut minor) = (0, 0);
    gl.GetIntegerv(gl::MAJOR_VERSION, &mut major);
    gl.GetIntegerv(gl::MINOR_VERSION, &mut minor);
    (major, minor) >= (3, 2)
}

impl Program {
    unsafe fn compile(gl: &Gles2, fragment: &str) -> Result<Self, GlesError> {
        let vertex = include_str!("shaders/tri.vert");
        // The corner polynomial is shared with C and SkSL. Only the
        // GLES 3.2 dialect has the precise qualifier. Select the dialect
        // once per context and specialize only the annotated operations.
        let id = if fragment.contains("/*@precise*/") && supports_precise(gl) {
            let vertex = vertex.replacen("#version 300 es", "#version 320 es", 1);
            let fragment = fragment
                .replacen("#version 300 es", "#version 320 es", 1)
                .replace("/*@precise*/", "precise");
            link_program(gl, &vertex, &fragment)?
        } else {
            link_program(gl, vertex, fragment)?
        };
        let loc = |name: &std::ffi::CStr| gl.GetUniformLocation(id, name.as_ptr());
        gl.UseProgram(id);
        gl.Uniform1i(loc(c"source"), 0);
        gl.Uniform1i(loc(c"pyramid"), 1);
        gl.Uniform1i(loc(c"field_tex"), 2);
        Ok(Self {
            id,
            origin: loc(c"origin"),
            axes: loc(c"axes"),
            offset: loc(c"offset"),
            popup: loc(c"popup"),
            lower_left: loc(c"lower_left"),
            factor: loc(c"factor"),
            unorm: loc(c"unorm"),
            src_rect: loc(c"src_rect"),
            dst_size: loc(c"dst_size"),
            mode: loc(c"mode"),
            copy_base: loc(c"copy_base"),
            optics: loc(c"u_opt"),
            control: loc(c"u_p"),
            boxes: loc(c"u_elem_box"),
            shapes: loc(c"u_elem_shape"),
            mips: loc(c"u_mip_rects"),
        })
    }

    unsafe fn begin(&self, gl: &Gles2, origin: Pixel, axes: [i32; 4]) {
        gl.UseProgram(self.id);
        gl.Uniform2i(self.origin, origin.x, origin.y);
        gl.Uniform4iv(self.axes, 1, axes.as_ptr());
    }
}

#[derive(Clone, Copy)]
pub struct Programs {
    capture: Program,
    reduce: Program,
    diamond: Program,
    face: Program,
    pub max_side: i32,
}

impl Programs {
    pub fn probe(renderer: &mut GlesRenderer) -> Result<(), GlesError> {
        if !renderer.capabilities().contains(&Capability::Blit)
            || !renderer.capabilities().contains(&Capability::_10Bit)
        {
            return Err(GlesError::UnsupportedPixelLayout);
        }
        let _: Self = Self::get(renderer)?;
        let half: GlesTexture = renderer.create_buffer(Fourcc::Abgr16161616f, (1, 1).into())?;
        renderer.with_context(|gl| unsafe {
            let pass = ScopedPass::begin(gl);
            pass.target(half.tex_id())
        })?
    }

    pub fn get(renderer: &mut GlesRenderer) -> Result<Self, GlesError> {
        if let Some(p) = renderer.egl_context().user_data().get::<Self>() {
            return Ok(*p);
        }
        // Context-local, like niri's built-in blur programs. Secondary
        // renderers initialize on first use.
        let p = renderer.with_context(|gl| unsafe {
            let mut previous = 0;
            gl.GetIntegerv(gl::CURRENT_PROGRAM, &mut previous);
            let mut max_side = 0;
            gl.GetIntegerv(gl::MAX_TEXTURE_SIZE, &mut max_side);
            let mut created = Vec::new();
            let mut compile = |src| {
                let program = Program::compile(gl, src)?;
                created.push(program.id);
                Ok::<_, GlesError>(program)
            };
            let result = (|| {
                Ok::<_, GlesError>(Programs {
                    capture: compile(concat!(
                        include_str!("shaders/common.glsl"),
                        include_str!("shaders/capture.frag")
                    ))?,
                    reduce: compile(concat!(
                        include_str!("shaders/common.glsl"),
                        include_str!("shaders/box.frag")
                    ))?,
                    diamond: compile(concat!(
                        include_str!("shaders/common.glsl"),
                        include_str!("shaders/diamond.frag")
                    ))?,
                    face: compile(concat!(
                        include_str!("shaders/common.glsl"),
                        include_str!("shaders/face.frag"),
                        include_str!("shaders/lg_optics.inc"),
                        include_str!("shaders/lg_shape.inc"),
                        include_str!("shaders/glass.sksl")
                    ))?,
                    max_side,
                })
            })();
            gl.UseProgram(previous as u32);
            if result.is_err() {
                for id in created {
                    gl.DeleteProgram(id);
                }
            }
            result
        })??;
        renderer.egl_context().user_data().insert_if_missing(|| p);
        Ok(p)
    }

    /// SAFETY: invoked only inside GlesFrame::with_context for the renderer
    /// that allocated these textures. All coordinates have been clipped.
    #[allow(clippy::too_many_arguments)]
    pub unsafe fn render(
        &self,
        gl: &Gles2,
        images: &Images,
        grid: &Grid,
        src: Rect,
        origin: Pixel,
        axes: [i32; 4],
        lower_left: Pixel,
        popup: Pixel,
        ink: Rect,
    ) -> Result<(), GlesError> {
        let state = ScopedPass::begin(gl);
        state.target(images.raw.id())?;
        // Use the frame we are drawing into, even when a previous offscreen
        // pass left a different FBO bound for reads.
        gl.BlitFramebuffer(
            src.loc.x,
            src.loc.y,
            src.loc.x + src.size.w,
            src.loc.y + src.size.h,
            0,
            0,
            src.size.w,
            src.size.h,
            gl::COLOR_BUFFER_BIT,
            gl::NEAREST,
        );

        let [x, y, end_x, end_y] = grid.crop;
        let (w, h) = (end_x - x, end_y - y);
        let raw = images.raw.id();
        let atlas = images.atlas.id();
        let first = if grid.levels == 1 && grid.skip == 0 {
            atlas
        } else {
            images.reduced.id()
        };
        state.target(first)?;
        let p = self.capture;
        p.begin(gl, origin, axes);
        bind(gl, gl::TEXTURE0, raw);
        gl.Uniform2i(p.lower_left, lower_left.x, lower_left.y);
        gl.Uniform1i(p.factor, grid.step);
        gl.Uniform1i(p.unorm, grid.unorm);
        gl.Uniform2i(p.dst_size, w, h);
        if first == atlas {
            // A one-texel crop with nonzero blur still fills a padded
            // base level. Never sample an uninitialized guard texel.
            draw(gl, 0, 0, grid.atlas[0], grid.atlas[1]);
        } else {
            draw(gl, 0, 0, w, h);
        }

        if first != atlas {
            let p = self.reduce;
            gl.UseProgram(p.id);
            gl.Uniform4i(p.src_rect, 0, 0, w, h);
            gl.Uniform2i(p.offset, grid.offset[0], grid.offset[1]);
            gl.Uniform1i(p.mode, 1 + grid.clamp);
            bind(gl, gl::TEXTURE0, first);
            let start = 1 - grid.skip as usize;
            if start == 1 {
                state.target(atlas)?;
                gl.Uniform1i(p.copy_base, 1);
                draw(gl, 0, 0, grid.mips[0][0] as i32, grid.mips[0][1] as i32);
            }
            gl.Uniform1i(p.copy_base, 0);
            for level in start..grid.levels as usize {
                let [dw, dh, y, x] = grid.mips[level].map(|v| v as i32);
                state.target(images.boxes.id())?;
                gl.UseProgram(p.id);
                if level != start {
                    let [sw, sh, sy, sx] = grid.mips[level - 1].map(|v| v as i32);
                    gl.Uniform4i(p.src_rect, sx, sy, sw, sh);
                    gl.Uniform2i(p.offset, 0, 0);
                    gl.Uniform1i(p.mode, 0);
                    bind(gl, gl::TEXTURE0, atlas);
                }
                gl.Uniform2i(p.dst_size, dw, dh);
                draw(gl, 0, 0, dw + 4, dh + 4);
                state.target(atlas)?;
                gl.UseProgram(self.diamond.id);
                gl.Uniform2i(self.diamond.offset, x, y);
                bind(gl, gl::TEXTURE0, images.boxes.id());
                draw(gl, x, y, dw, dh);
            }
        }

        state.target(images.lens.id())?;
        let p = self.face;
        p.begin(gl, origin, axes);
        gl.ClearBufferfv(gl::COLOR, 0, [0f32; 4].as_ptr());
        bind(gl, gl::TEXTURE0, raw);
        bind(gl, gl::TEXTURE1, atlas);
        gl.Uniform2i(p.popup, popup.x, popup.y);
        gl.Uniform2i(p.offset, ink.loc.x, ink.loc.y);
        gl.Uniform4fv(p.optics, 14, grid.optics.as_ptr().cast());
        gl.Uniform4fv(p.mips, 16, grid.mips.as_ptr().cast());
        // Separate clusters may have overlapping rectangular bounds.
        // Premultiplied source-over leaves transparent gaps intact.
        if images.clusters.len() > 1 {
            gl.Enable(gl::BLEND);
        }
        for layer in &images.clusters {
            let field = layer.field.as_ref().map_or(raw, |(t, _)| t.tex_id());
            bind(gl, gl::TEXTURE2, field);
            let c = &layer.uniforms;
            gl.Uniform4fv(p.control, 14, c.p.as_ptr().cast());
            gl.Uniform4fv(p.boxes, 8, c.boxes.as_ptr().cast());
            gl.Uniform4fv(p.shapes, 8, c.shapes.as_ptr().cast());
            let b = layer.crop;
            draw(
                gl,
                b.loc.x - ink.loc.x,
                b.loc.y - ink.loc.y,
                b.size.w,
                b.size.h,
            );
        }
        drop(state);
        let err = gl.GetError();
        if err != gl::NO_ERROR {
            warn!("live glass GPU error {err:#x}");
            return Err(GlesError::BlitError);
        }
        Ok(())
    }
}

unsafe fn draw(gl: &Gles2, x: i32, y: i32, w: i32, h: i32) {
    gl.Viewport(x, y, w, h);
    gl.DrawArrays(gl::TRIANGLES, 0, 3);
}

unsafe fn bind(gl: &Gles2, unit: u32, texture: u32) {
    gl.ActiveTexture(unit);
    gl.BindTexture(gl::TEXTURE_2D, texture);
    gl.TexParameteri(gl::TEXTURE_2D, gl::TEXTURE_MIN_FILTER, gl::LINEAR as i32);
    gl.TexParameteri(gl::TEXTURE_2D, gl::TEXTURE_MAG_FILTER, gl::LINEAR as i32);
    gl.TexParameteri(gl::TEXTURE_2D, gl::TEXTURE_WRAP_S, gl::CLAMP_TO_EDGE as i32);
    gl.TexParameteri(gl::TEXTURE_2D, gl::TEXTURE_WRAP_T, gl::CLAMP_TO_EDGE as i32);
}

// Restore both framebuffer bindings and the renderer's GL state even
// when a driver rejects one of the intermediate render targets.
struct ScopedPass<'a> {
    gl: &'a Gles2,
    fbo: u32,
    read: i32,
    draw: i32,
    viewport: [i32; 4],
    program: i32,
    unit: i32,
    textures: [i32; 3],
    enabled: [bool; 3],
}
const CAPS: [u32; 3] = [gl::BLEND, gl::SCISSOR_TEST, gl::DITHER];

impl<'a> ScopedPass<'a> {
    unsafe fn begin(gl: &'a Gles2) -> Self {
        let get = |key| {
            let mut v = 0;
            gl.GetIntegerv(key, &mut v);
            v
        };
        let read = get(gl::READ_FRAMEBUFFER_BINDING);
        let draw = get(gl::DRAW_FRAMEBUFFER_BINDING);
        let mut viewport = [0; 4];
        gl.GetIntegerv(gl::VIEWPORT, viewport.as_mut_ptr());
        let program = get(gl::CURRENT_PROGRAM);
        let unit = get(gl::ACTIVE_TEXTURE);
        let textures = std::array::from_fn(|i| {
            gl.ActiveTexture(gl::TEXTURE0 + i as u32);
            get(gl::TEXTURE_BINDING_2D)
        });
        let enabled = CAPS.map(|cap| {
            let on = gl.IsEnabled(cap) != gl::FALSE;
            gl.Disable(cap);
            on
        });
        let mut fbo = 0;
        gl.GenFramebuffers(1, &mut fbo);
        gl.BindFramebuffer(gl::READ_FRAMEBUFFER, draw as u32);
        gl.BindFramebuffer(gl::DRAW_FRAMEBUFFER, fbo);
        Self {
            gl,
            fbo,
            read,
            draw,
            viewport,
            program,
            unit,
            textures,
            enabled,
        }
    }

    unsafe fn target(&self, id: u32) -> Result<(), GlesError> {
        self.gl.FramebufferTexture2D(
            gl::DRAW_FRAMEBUFFER,
            gl::COLOR_ATTACHMENT0,
            gl::TEXTURE_2D,
            id,
            0,
        );
        if self.gl.CheckFramebufferStatus(gl::DRAW_FRAMEBUFFER) != gl::FRAMEBUFFER_COMPLETE {
            return Err(GlesError::FramebufferBindingError);
        }
        Ok(())
    }
}

impl Drop for ScopedPass<'_> {
    fn drop(&mut self) {
        // SAFETY: the scope is entirely inside the current GL frame.
        unsafe {
            let gl = self.gl;
            gl.BindFramebuffer(gl::DRAW_FRAMEBUFFER, self.draw as u32);
            gl.BindFramebuffer(gl::READ_FRAMEBUFFER, self.read as u32);
            gl.DeleteFramebuffers(1, &self.fbo);
            gl.UseProgram(self.program as u32);
            for (i, id) in self.textures.iter().enumerate() {
                gl.ActiveTexture(gl::TEXTURE0 + i as u32);
                gl.BindTexture(gl::TEXTURE_2D, *id as u32);
            }
            gl.ActiveTexture(self.unit as u32);
            let [x, y, w, h] = self.viewport;
            gl.Viewport(x, y, w, h);
            for (cap, on) in CAPS.into_iter().zip(self.enabled) {
                if on {
                    gl.Enable(cap);
                } else {
                    gl.Disable(cap);
                }
            }
        }
    }
}
