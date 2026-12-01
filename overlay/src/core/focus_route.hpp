// SPDX-License-Identifier: GPL-3.0-or-later
// Which way the open panel takes the controller, chosen at run time and VERIFIED by what the
// panel actually receives (pure: no clock, no Mono, no LncUtil; overlay/tests/focus_route.cpp).
//
// Two routes (worker.cpp hold_game):
//   managed  ShellUI's own: LayerManager.s_processFocusController.SetControllerFocus(ShellUI) and
//            Application.SuspendInputEvents (technique published by Booskazed/ps5-discord,
//            community branch, overlay/src/core/worker.cpp take_focus_managed)
//   lnc      sceLncUtilSetControllerFocus(ShellUI) (the 13.00 path; on 13.60 it answers 0 and
//            changes nothing)
//
// A call that "returns OK" proves nothing, so a route counts as working only when the pad hook
// sees a NEW button press (a press edge of a button not already held when the route was taken:
// the Options press that opened the panel does not count) while the panel holds the controller.
// Order: a route verified earlier this session; else managed; else lnc. A route whose call
// failed, or that shows no press within kVerifyMs, is followed by the other one ADDED on top
// (escalation, never a swap: both together is exactly the pre-verification behaviour, so a
// player who simply pressed nothing for a moment loses nothing). A route that times out is
// "suspect" for later holds; a verified one is preferred from then on.
#pragma once
#include <cstdint>

namespace focus
{

enum class Route : std::uint8_t
{
    none = 0,
    managed = 1,
    lnc = 2,
};

inline const char *route_name(Route r)
{
    return r == Route::managed ? "layermanager" : r == Route::lnc ? "lncutil" : "none";
}

class Router
{
  public:
    static constexpr std::uint64_t kVerifyMs = 2500;

    // Bit 2 of focus-mode.bin: LncUtil first (owner's override, no rebuild).
    Route first(bool managed_ok, bool lnc_ok, bool lnc_first = false) const
    {
        if (preferred_ == Route::managed && managed_ok)
            return Route::managed;
        if (preferred_ == Route::lnc && lnc_ok)
            return Route::lnc;
        if (lnc_first && lnc_ok)
            return Route::lnc;
        if (managed_ok && !suspect_managed_)
            return Route::managed;
        if (lnc_ok && !suspect_lnc_)
            return Route::lnc;
        return managed_ok ? Route::managed : lnc_ok ? Route::lnc : Route::none;
    }
    Route other(Route r, bool managed_ok, bool lnc_ok) const
    {
        if (r == Route::managed)
            return lnc_ok ? Route::lnc : Route::none;
        if (r == Route::lnc)
            return managed_ok ? Route::managed : Route::none;
        return Route::none;
    }

    // A hold starts (the panel opened). edges: the pad hook's press-edge counter now.
    void hold(std::uint64_t edges)
    {
        engaged_ = 0;
        current_ = Route::none;
        verified_ = false;
        exhausted_ = false;
        edges_at_take_ = edges;
    }
    // A route was just taken. call_ok: every call it made answered success; state: ShellUI's own
    // record agrees (1), disagrees (0), unknown (-1). The window restarts from now.
    void taken(Route r, bool call_ok, int state, std::uint64_t edges, std::uint64_t now)
    {
        engaged_ |= bit(r);
        current_ = r;
        failed_now_ = !call_ok || state == 0;
        taken_at_ = now;
        edges_at_take_ = edges;
    }
    // Every update while held: the route to ADD now (Route::none: nothing to do).
    Route tick(std::uint64_t edges, std::uint64_t now, bool managed_ok, bool lnc_ok)
    {
        if (current_ == Route::none || verified_ || exhausted_)
            return Route::none;
        if (edges != edges_at_take_)
        {
            verified_ = true;
            verified_after_ = now - taken_at_;
            preferred_ = current_;
            (current_ == Route::managed ? suspect_managed_ : suspect_lnc_) = false;
            return Route::none;
        }
        if (!failed_now_ && now - taken_at_ < kVerifyMs)
            return Route::none;
        if (!failed_now_) // nothing reached the panel in the window
            (current_ == Route::managed ? suspect_managed_ : suspect_lnc_) = true;
        if (preferred_ == current_)
            preferred_ = Route::none;
        Route next = other(current_, managed_ok, lnc_ok);
        if (next == Route::none || (engaged_ & bit(next)))
        {
            exhausted_ = true; // every route is in; logged once by the caller
            last_failed_ = current_;
            return Route::none;
        }
        last_failed_ = current_;
        return next;
    }
    void released()
    {
        current_ = Route::none;
        engaged_ = 0;
    }

    bool verified() const { return verified_; }
    bool exhausted() const { return exhausted_; }
    Route current() const { return current_; }
    Route preferred() const { return preferred_; }
    Route last_failed() const { return last_failed_; }
    bool engaged(Route r) const { return (engaged_ & bit(r)) != 0; }
    bool suspect(Route r) const { return r == Route::managed ? suspect_managed_ : r == Route::lnc && suspect_lnc_; }
    bool failed_call() const { return failed_now_; }
    std::uint64_t verified_after() const { return verified_after_; }

  private:
    static unsigned bit(Route r) { return 1u << static_cast<unsigned>(r); }
    Route current_ = Route::none, preferred_ = Route::none, last_failed_ = Route::none;
    unsigned engaged_ = 0;
    bool verified_ = false, exhausted_ = false, failed_now_ = false;
    bool suspect_managed_ = false, suspect_lnc_ = false;
    std::uint64_t taken_at_ = 0, edges_at_take_ = 0, verified_after_ = 0;
};

// The pad hook's side: a press edge is a button down now that was up at the last poll and was
// not already held when the route was taken (the opening press). Returns the new edges.
inline std::uint32_t press_edges(std::uint32_t now_buttons, std::uint32_t prev_buttons, std::uint32_t held_at_take)
{
    return now_buttons & ~prev_buttons & ~held_at_take;
}

} // namespace focus
