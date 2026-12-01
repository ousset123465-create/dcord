// SPDX-License-Identifier: GPL-3.0-or-later
// overlay/src/core/focus_route.hpp: the controller-focus route order, fallback and verification.
// The two routes are mocked: a Console decides whether a taken route makes presses reach the
// pad hook (what 13.60 does: LncUtil answers 0 and nothing arrives; LayerManager works).
#include "../src/core/focus_route.hpp"

#include <cstdio>

using focus::Route;
using focus::Router;

static int checks = 0;
#define CHECK(c)                                                                                                       \
    do                                                                                                                 \
    {                                                                                                                  \
        ++checks;                                                                                                      \
        if (!(c))                                                                                                      \
        {                                                                                                              \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                                          \
            return 1;                                                                                                  \
        }                                                                                                              \
    } while (0)

// A mock console: which route really routes the pad, what each call answers.
struct Console
{
    bool managed_available = true, lnc_available = true;
    bool managed_works = true, lnc_works = true; // presses reach the panel once taken
    bool managed_call_ok = true;                 // invoke answered without an exception
    int lnc_rc = 0;                              // what sceLncUtilSetControllerFocus answers
    bool managed_taken = false, lnc_taken = false;
    std::uint64_t edges = 0;
    int lnc_calls = 0, managed_calls = 0;
    // Takes a route as worker.cpp engage() does; returns (call_ok, state).
    void take(Router &r, Route route, std::uint64_t now)
    {
        bool ok = false;
        int state = -1;
        if (route == Route::managed)
        {
            ++managed_calls;
            managed_taken = true;
            ok = managed_call_ok;
            state = managed_call_ok && managed_works ? 1 : 0; // LayerManager's own record
        }
        else if (route == Route::lnc)
        {
            ++lnc_calls;
            lnc_taken = true;
            ok = lnc_rc == 0; // "OK" proves nothing on 13.60
        }
        r.taken(route, ok, state, edges, now);
    }
    // The player presses a button: an edge reaches the pad hook only if a working route is in.
    void press()
    {
        if ((managed_taken && managed_works && managed_call_ok) || (lnc_taken && lnc_works))
            ++edges;
    }
    void release()
    {
        managed_taken = lnc_taken = false;
    }
};

// Runs one hold: take the first route, then tick every 100 ms for `ms`, pressing at `press_at`
// (0: never). Returns the router's final route set.
static void run_hold(Router &r, Console &c, std::uint64_t &now, std::uint64_t ms, std::uint64_t press_every)
{
    r.hold(c.edges);
    const Route first = r.first(c.managed_available, c.lnc_available);
    if (first != Route::none)
        c.take(r, first, now);
    for (std::uint64_t t = 0; t < ms; t += 100)
    {
        now += 100;
        if (press_every && t % press_every == press_every - 100)
            c.press();
        const Route add = r.tick(c.edges, now, c.managed_available, c.lnc_available);
        if (add != Route::none)
            c.take(r, add, now);
    }
    r.released();
    c.release();
}

int main()
{
    std::uint64_t now = 1000;
    // 1. Order: LayerManager first when it resolved; LncUtil when it did not; the owner's override.
    {
        Router r;
        CHECK(r.first(true, true) == Route::managed);
        CHECK(r.first(false, true) == Route::lnc);
        CHECK(r.first(true, false) == Route::managed);
        CHECK(r.first(false, false) == Route::none);
        CHECK(r.first(true, true, true) == Route::lnc);
        std::printf("ok order: layermanager > lncutil, override bit picks lncutil\n");
    }
    // 2. 13.60: LayerManager works -> verified on the first press, LncUtil never called.
    {
        Router r;
        Console c;
        c.lnc_works = false;
        run_hold(r, c, now, 3000, 500);
        CHECK(r.preferred() == Route::managed && c.lnc_calls == 0 && c.managed_calls == 1);
        CHECK(r.verified_after() <= 500);
        std::printf("ok 13.60: layermanager verified after %llu ms, lncutil not called\n",
                    static_cast<unsigned long long>(r.verified_after()));
    }
    // 3. THE REPORTED BUG: LncUtil returns OK but no events -> switch to LayerManager.
    //    (LayerManager unavailable at first pick, e.g. focus-mode override lnc-first.)
    {
        Router r;
        Console c;
        c.lnc_works = false;
        r.hold(c.edges);
        const Route first = r.first(true, true, /*lnc_first=*/true);
        CHECK(first == Route::lnc);
        c.take(r, first, now);
        CHECK(!r.failed_call()); // rc 0: looks fine
        bool switched = false;
        std::uint64_t switched_at = 0;
        for (std::uint64_t t = 0; t < 6000; t += 100)
        {
            now += 100;
            c.press(); // the player hammers buttons: nothing arrives via LncUtil
            const Route add = r.tick(c.edges, now, true, true);
            if (add == Route::managed)
            {
                switched = true;
                switched_at = t + 100;
                c.take(r, add, now);
            }
        }
        CHECK(switched && switched_at == Router::kVerifyMs);
        CHECK(r.verified() && r.engaged(Route::managed) && r.engaged(Route::lnc));
        CHECK(r.suspect(Route::lnc) && r.preferred() == Route::managed);
        r.released();
        c.release();
        // The next hold goes straight to LayerManager even with the override bit (verified wins).
        CHECK(r.first(true, true, true) == Route::managed);
        std::printf("ok lncutil-ok-no-events: switched to layermanager after %llu ms, preferred from then on\n",
                    static_cast<unsigned long long>(switched_at));
    }
    // 4. 13.00: LayerManager call throws (or ShellUI's record disagrees) -> LncUtil at once.
    {
        Router r;
        Console c;
        c.managed_call_ok = false;
        r.hold(c.edges);
        c.take(r, r.first(true, true), now);
        CHECK(r.failed_call());
        now += 16;
        const Route add = r.tick(c.edges, now, true, true);
        CHECK(add == Route::lnc); // no 2.5 s wait for a call that failed
        c.take(r, add, now);
        now += 300;
        c.press();
        CHECK(r.tick(c.edges, now, true, true) == Route::none && r.verified() && r.preferred() == Route::lnc);
        r.released();
        c.release();
        CHECK(r.first(true, true) == Route::lnc);
        std::printf("ok 13.00: layermanager failed call -> lncutil immediately, verified, preferred\n");
    }
    // 5. Neither works: both engaged once, exhausted, no loop.
    {
        Router r;
        Console c;
        c.managed_works = false;
        c.lnc_works = false;
        run_hold(r, c, now, 10000, 300);
        CHECK(c.managed_calls == 1 && c.lnc_calls == 1);
        CHECK(r.exhausted() || !r.verified());
        CHECK(r.suspect(Route::lnc));
        std::printf("ok none works: each route tried once, exhausted (logged once), no retry loop\n");
    }
    // 6. Idle player (no presses) on a working route: the other is ADDED, nothing taken away.
    {
        Router r;
        Console c;
        r.hold(c.edges);
        c.take(r, r.first(true, true), now);
        now += Router::kVerifyMs;
        const Route add = r.tick(c.edges, now, true, true);
        CHECK(add == Route::lnc);
        c.take(r, add, now);
        CHECK(r.engaged(Route::managed) && r.engaged(Route::lnc)); // escalation, not a swap
        c.press();
        now += 100;
        r.tick(c.edges, now, true, true);
        CHECK(r.verified());
        std::printf("ok idle: no false negative harm, both routes stay in (pre-verification behaviour)\n");
    }
    // 7. Press edges: the opening Options press does not count; a new press does.
    {
        const std::uint32_t options = 1u << 3, cross = 1u << 14;
        CHECK(focus::press_edges(options, 0, options) == 0);
        CHECK(focus::press_edges(options | cross, options, options) == cross);
        CHECK(focus::press_edges(options | cross, options | cross, 0) == 0); // held, no edge
        std::printf("ok edges: opening press excluded, held buttons not re-counted\n");
    }
    std::printf("focus_route: %d checks passed\n", checks);
    return 0;
}
