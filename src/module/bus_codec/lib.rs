//! Typed wire codec used inside the WAMR provider. No socket/event-loop backend.
#[cfg(not(test))]
#[path = "../rust_allocator.rs"]
mod allocator;
#[path = "../bus_body.rs"]
mod body;
#[path = "../bus_wire.rs"]
mod envelope;
#[path = "../../providers/tray_item.rs"]
mod item;
#[path = "../bus_menu.rs"]
mod menu;
#[path = "../bus_message.rs"]
mod message;
