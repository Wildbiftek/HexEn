#pragma once
#include "presentation_policy.hpp"
#include <array>
#include <cstdint>
#include <string_view>

namespace hexen::pipeline {
// Renderer selection and stage topology are pure functions, also used by
// offline replay. Handles, deadlines and resource ownership stay in adapters.
enum class Stage {
    Capture,
    Base,
    Rate,
    History,
    Sampling,
    P1,
    P2,
    Alignment,
    Prediction,
    Tiles,
    Reconstruct,
    Present,
    Deadline,
    Midpoint,
    Pair,
    Bypass,
    Model,
    Image,
    Compare,
    Metrics,
    System
};
enum class Mode { Async, Sync, Frames };
struct Plan {
    Mode mode = Mode::Async;
    Rate rate = Rate::Full;
    bool enabled = true, pair = false, history = false, sampling = false, motion = true;
    bool automatic = false, prediction = false, tiles = false, midpoint = false;
    const char *rate_blocker() const {
        if (mode != Mode::Async)
            return "Switch to Async for reduced neural rates.";
        if (automatic)
            return "Choose a manual preset to control neural rate.";
        if (!motion)
            return "Enable Local motion to reuse lighting.";
        if (sampling)
            return "Turn off foveation to reduce neural rate.";
        return nullptr;
    }
    Rate effective() const { return rate_blocker() ? Rate::Full : rate; }
    bool interpolate() const { return mode == Mode::Frames || (mode == Mode::Sync && midpoint); }
    bool supports_tiles() const {
        return interpolate() || effective() == Rate::AdaptiveHalf ||
               (effective() != Rate::Full && prediction);
    }
};
struct Route {
    std::array<Stage, 18> stages{};
    unsigned count = 0;
    bool fork = false;
    // Stage order is for the inspector. Edges carry the real dependencies,
    // including the original image at the join and the guide at alignment.
    enum class Feed { Image, Edit, Guide, CompletedPair };
    struct Edge {
        Stage from, to;
        Feed feed;
    };
    std::array<Edge, 24> edges{};
    unsigned links = 0;
    void add(Stage id) {
        using S = Stage;
        if (count) {
            auto previous = stages[count - 1];
            if (fork && id == S::Rate)
                previous = S::Capture;
            auto input = id == S::Midpoint || (id == S::Tiles && !fork)               ? Feed::CompletedPair
                         : fork && id != S::Base && id != S::Present && id != S::Rate ? Feed::Edit
                                                                                      : Feed::Image;
            edges[links++] = {previous, id, input};
            if (fork && id == S::Alignment)
                edges[links++] = {S::Base, id, Feed::Guide};
            if (fork && id == S::Reconstruct)
                edges[links++] = {S::Base, id, Feed::Image};
        }
        stages[count++] = id;
    }
    bool has(Stage from, Stage to, Feed feed) const {
        for (unsigned i = 0; i < links; i++)
            if (edges[i].from == from && edges[i].to == to && edges[i].feed == feed)
                return true;
        return false;
    }
    bool contains(Stage id) const {
        for (unsigned i = 0; i < count; i++)
            if (stages[i] == id)
                return true;
        return false;
    }
};
inline Route resolve(const Plan &p, bool expand = false) {
    using S = Stage;
    Route r;
    if (!p.enabled) {
        r.add(S::Bypass);
        return r;
    }
    r.add(S::Capture);
    if (p.mode == Mode::Frames)
        r.add(S::Pair);
    else {
        r.fork = p.mode == Mode::Async;
        if (r.fork)
            r.add(S::Base);
        r.add(r.fork ? S::Rate : S::Deadline);
        if (p.history || expand)
            r.add(S::History);
        if (p.sampling || expand)
            r.add(S::Sampling);
        r.add(S::P1);
        if (p.pair)
            r.add(S::P2);
        if (r.fork) {
            r.add(S::Alignment);
            if (p.prediction || expand)
                r.add(S::Prediction);
            if (p.tiles || expand)
                r.add(S::Tiles);
        }
        r.add(S::Reconstruct);
    }
    if (p.interpolate()) {
        if (p.tiles || expand)
            r.add(S::Tiles);
        r.add(S::Midpoint);
    }
    r.add(S::Present);
    return r;
}
// A same-grid second pass reuses the first input. Only mixed pairs
// have a second rectangle stacked in the compact capture texture.
inline constexpr bool matched_layout(std::string_view id,bool pair,int low_w,int low_h,int w,int h) {
    struct Layout { std::string_view name; int low_w,low_h,w,h; };
    constexpr Layout tested[]={
        {"1x_320",0,0,320,192},{"1x_384",0,0,384,224},{"1x_448",0,0,448,256},
        {"1x_512",0,0,512,288},{"1x_640",0,0,640,360},
        {"2x_320",0,0,320,192},{"2x_384",0,0,384,224},{"2x_512",0,0,512,288},
        {"2x_320_384",320,192,384,224},{"2x_384_512",384,224,512,288},
        {"2x_384_640",384,224,640,360},{"2x_512_640",512,288,640,360}
    };
    for(const auto& t:tested)
        if(id==t.name) return pair==(t.name.front()=='2') && low_w==t.low_w &&
            low_h==t.low_h && w==t.w && h==t.h;
    return false;
}

// Additional qualification after matched_layout and the device/driver gate.
inline constexpr bool shared_sync_input(int family,int low_w,int low_h,int w,int h) {
    return family==1 && low_w==320 && low_h==192 && w==384 && h==224;
}

// The copy is cheap when the producer is slow. Require sustained input
// pressure before switching. Keep measuring actual pickup rate on the
// shared path, where the latency being avoided is no longer observable.
struct SyncInputPolicy {
    bool shared=false;
    unsigned samples=0, delayed=0, windows=0;
    double start=0, last=0;
    void observe(double pickup,double ready) {
        if (!(pickup>0 && ready>=pickup) || (last && (pickup<=last || pickup-last>150))) {
            *this={};
            return;
        }
        if (!samples) start=pickup;
        last=pickup;
        delayed+=ready-pickup>=4;
        if (++samples<32) return;
        const double elapsed=pickup-start;
        if (!shared) shared=elapsed<=31*25. && delayed>=8;
        else if (elapsed>=31*28. || ++windows>=16) shared=false;
        if (!shared) windows=0;
        samples=delayed=0;
    }
};

struct Renderer {
    Output request;
    bool qualified, hybrid, exact, failed;
    const char *dx12_blocker() const {
        if (!qualified)
            return "Requires an eligible X2 graphics driver and FP16.";
        if (failed)
            return "DX12 failed. Use DX11 or retry after changing the driver.";
        if (!hybrid)
            return "Use Native Async, unified preset, Window WGC and standard post view.";
        if (!exact)
            return "Needs capture exclusion and a two-slot opaque window.";
        return nullptr;
    }
    bool dx12() const {
        return (request==Output::Auto || request==Output::Dx12) && !dx12_blocker();
    }
    bool overlap(bool release, int slots) const {
        return release && slots==2 && dx12();
    }
};
} // namespace hexen::pipeline
