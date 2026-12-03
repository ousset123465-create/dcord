// SPDX-License-Identifier: GPL-3.0-or-later
// Which presses keep the panel's hold alive (deliverables-29/BUILD-LOG.md, change 1).
//
// While the panel holds the controller, hold_idle_ms (30 s) without input gives it back. Before
// this change every press restarted that clock, whether the panel did anything with it or not: a
// panel that stopped answering kept the PS5's menus deaf for as long as someone pressed buttons
// (Home included). Now only a press the panel handled restarts it:
//  - the app's on_pad changed something through the Builder (drew, sent a command, closed the
//    panel...). Reads (screen size, text width, held buttons, the clock) and log lines do not count;
//  - or the button recorder is on: it takes every press (it polls held buttons, not on_pad).
// And never while the core's feed is stale: a panel showing a dead core's state is not answering,
// whatever it draws. Presses that do not count do not extend the window: they count toward the
// way out. The 4 s Circle-alone escape and the 15 s core-stale close are unchanged.
#pragma once
#include <cstdint>
#include <type_traits>

#include "../app/overlay_ui.hpp"

namespace overlay::pad_handled {

// Wraps a Builder for one on_pad call and counts the calls that change something.
class Counting {
public:
    explicit Counting(const oui::Builder& inner):inner_vt(inner.vt),inner_ctx(inner.ctx){}
    oui::Builder builder(){return oui::Builder{&vt,this};}
    unsigned effects() const{return count;}

private:
    template<class F> struct Fwd;
    template<class R,class... A> struct Fwd<R(*)(void*,A...)> {
        template<R(*oui::Builder::Vt::*field)(void*,A...),bool effect>
        static R call(void* self,A... a){
            auto* c=static_cast<Counting*>(self);
            if(effect)++c->count;
            const auto f=c->inner_vt?c->inner_vt->*field:nullptr;
            if(f)return f(c->inner_ctx,a...);
            if constexpr(std::is_floating_point_v<R>)return -1;
            else return R{};
        }
    };
#define OVERLAY_COUNT(field,effect) Fwd<decltype(oui::Builder::Vt::field)>::template call<&oui::Builder::Vt::field,effect>
    static constexpr oui::Builder::Vt vt{
        .add_panel_fn=OVERLAY_COUNT(add_panel_fn,true),
        .add_label_fn=OVERLAY_COUNT(add_label_fn,true),
        .set_text_fn=OVERLAY_COUNT(set_text_fn,true),
        .set_visible_fn=OVERLAY_COUNT(set_visible_fn,true),
        .set_color_fn=OVERLAY_COUNT(set_color_fn,true),
        .screen_w_fn=OVERLAY_COUNT(screen_w_fn,false),
        .screen_h_fn=OVERLAY_COUNT(screen_h_fn,false),
        .set_capture_fn=OVERLAY_COUNT(set_capture_fn,true),
        .send_fn=OVERLAY_COUNT(send_fn,true),
        .add_image_fn=OVERLAY_COUNT(add_image_fn,true),
        .set_image_fn=OVERLAY_COUNT(set_image_fn,true),
        .set_tint_fn=OVERLAY_COUNT(set_tint_fn,true),
        .set_text_style_fn=OVERLAY_COUNT(set_text_style_fn,true),
        .set_rect_fn=OVERLAY_COUNT(set_rect_fn,true),
        .set_hold_fn=OVERLAY_COUNT(set_hold_fn,true),
        .send_text_fn=OVERLAY_COUNT(send_text_fn,true),
        .text_width_fn=OVERLAY_COUNT(text_width_fn,false),
        .set_text_valign_fn=OVERLAY_COUNT(set_text_valign_fn,true),
        .set_open_fn=OVERLAY_COUNT(set_open_fn,true),
        .set_recording_fn=OVERLAY_COUNT(set_recording_fn,true),
        .held_buttons_fn=OVERLAY_COUNT(held_buttons_fn,false),
        .now_ms_fn=OVERLAY_COUNT(now_ms_fn,false),
        .set_mute_chord_fn=OVERLAY_COUNT(set_mute_chord_fn,true),
        .log_fn=OVERLAY_COUNT(log_fn,false)};
#undef OVERLAY_COUNT
    const oui::Builder::Vt* inner_vt;
    void* inner_ctx;
    unsigned count=0;
};

// The core beats text.bin every second: older than this, the panel shows a core that may be gone.
constexpr std::uint64_t feed_fresh_ms=5000;

// After one on_pad call while holding: does it restart the hold's idle clock?
// effects: Counting::effects() of that call; down: the presses handed to it; recording: the
// button recorder is on; fed: when text.bin last changed (0: not yet known).
inline bool extends_hold(unsigned effects,std::uint32_t down,bool recording,std::uint64_t now,std::uint64_t fed){
    const bool handled=effects>0||(recording&&down!=0);
    if(!handled)return false;
    if(fed&&now>fed&&now-fed>feed_fresh_ms)return false;
    return true;
}

} // namespace overlay::pad_handled
