//! Keep the foreground on the same composition path as its effect.
//! No opaque culling or plane promotion may skip the sampling pass.
//! Smithay draws back to front, so the capture result is available
//! before any foreground buffer is sampled.
use super::Plan;
use crate::render_helpers::renderer::NiriRenderer;
use smithay::backend::renderer::element::{
    surface::WaylandSurfaceRenderElement, Element, Id, RenderElement,
};
use smithay::backend::renderer::utils::{CommitCounter, DamageSet};
use smithay::backend::renderer::Renderer;
use smithay::utils::{user_data::UserDataMap, Buffer, Physical, Rectangle, Scale, Transform};
use std::rc::Rc;

#[derive(Debug)]
pub struct Foreground<R: Renderer>(pub WaylandSurfaceRenderElement<R>, pub Rc<Plan>);
impl<R: NiriRenderer> Element for Foreground<R> {
    fn id(&self) -> &Id {
        self.0.id()
    }
    fn current_commit(&self) -> CommitCounter {
        self.0.current_commit()
    }
    fn src(&self) -> Rectangle<f64, Buffer> {
        self.0.src()
    }
    fn transform(&self) -> Transform {
        self.0.transform()
    }
    fn geometry(&self, scale: Scale<f64>) -> Rectangle<i32, Physical> {
        self.0.geometry(scale)
    }
    fn damage_since(
        &self,
        scale: Scale<f64>,
        commit: Option<CommitCounter>,
    ) -> DamageSet<i32, Physical> {
        self.0.damage_since(scale, commit)
    }
    fn alpha(&self) -> f32 {
        self.0.alpha()
    }
}

impl<R: NiriRenderer> RenderElement<R> for Foreground<R> {
    fn draw(
        &self,
        frame: &mut R::Frame<'_, '_>,
        src: Rectangle<f64, Buffer>,
        dst: Rectangle<i32, Physical>,
        damage: &[Rectangle<i32, Physical>],
        opaque: &[Rectangle<i32, Physical>],
        cache: Option<&UserDataMap>,
    ) -> Result<(), R::Error> {
        if self.1.retry.get() {
            return Ok(());
        }
        self.0.draw(frame, src, dst, damage, opaque, cache)
    }
}
