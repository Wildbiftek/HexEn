#pragma once
#include <d3dcompiler.h>
#include <functional>
#include <mutex>
#include <unordered_map>
#include "hybrid_shader.hpp"
#include "effect_cadence.hpp"
#include "gpu_antiflicker.hpp"

// Include in the player after the DXGI/WinRT helpers. The capture thread
// alone owns the immediate context and all resources in this object.
#include "dx12_hybrid.hpp"
struct HybridStats {
    // Capture-thread ledger. A slot can be picked up after its opportunity
    // closed. Bind by capture index, never by proximity to a display time.
    struct Opportunity {
        const char* stage="inactive";
        int observed=-1,live=-1;
        long long real=0,fill=0;
        friend void to_json(Json& j,const Opportunity& o) {
            j=Json::array({o.real,o.fill,o.observed,o.live,o.stage});
        }
    };
    std::vector<Opportunity> opportunities;
    hexen::ProxyRouter::Stats balance;
    hexen::FinalDrawPolicy::Stats final_draw;
    hexen::SubmissionWindow::Stats window;
    Dx12QueueTrace::Rows queue_rows;
    // QPC milliseconds: stable WGC callback (zero if ambiguous), drain
    // start/end and CPU Present. No additional GPU work for these clocks.
    std::vector<std::array<double,4>> capture_clock;
    std::vector<std::array<long long,2>> api_calls;
    std::vector<std::array<long long,2>> slip_calls;
    std::vector<long long> retry_calls;
    std::vector<long long> layer_calls;
    std::vector<std::array<int,2>> slip_sizes;
    std::vector<std::array<int,3>> player_layouts;
    uint64_t slip_fused=0, slip_samples=0, slip_supported=0, slip_busy=0, slip_source=0, slip_quiet=0, slip_eco=0;
    uint64_t slip_early=0, slip_early_valid=0, slip_saved_wait=0;
    uint64_t slip_power=0, slip_age=0, slip_period=0, slip_warm=0;
    double slip_warm_ms=0;
    std::array<uint64_t,5> slip_window{};
    uint64_t protected_reals=0, late_fences=0, late_slots=0, prepared_fills=0, confirmed_fills=0, standard_fills=0;
    uint64_t slip_pending=0, slip_quality=0, slip_unconfirmed=0, slip_bypass=0;
    std::array<uint64_t,slipstream::Governor::Count> governor_bins{};
    uint64_t reserved=0, predictive_reject=0, cost_veto=0;
    uint64_t rejoined=0, primed=0, slow_samples=0;
    std::array<uint64_t,5> power_holds{};
    std::array<uint64_t,slipstream::Governor::ModeCount> degrade_modes{};
    std::array<uint64_t,slipstream::Governor::TrCount> degrade_reasons{};
    uint64_t degrade_transitions=0, degrade_rejected=0, degrade_missed_real=0;
    uint64_t degrade_recover_episodes=0, degrade_recover_frames=0;
    uint64_t placement_skips=0, placement_good=0, placement_bad=0, placement_unknown=0;
    void placement_grade(slipstream::PlacementGuard::Grade g) {
        placement_good+=g==slipstream::PlacementGuard::Centered;
        placement_bad+=g==slipstream::PlacementGuard::Uneven;
        placement_unknown+=g==slipstream::PlacementGuard::Unknown;
    }
    slipstream::MotionAudit motion_audit{},observer_audit{};
    std::vector<int> lens_indices;
    std::vector<long long> lens_calls,depth_calls;
    std::vector<std::array<long long,2>> depth_tags; // source opportunity, observer completion QPC
    bool cap_backoff=false;
    uint64_t nominal_samples=0, confirmation_retries=0, retry_matches=0;
    uint64_t protected_slots=0,missing_hold=0;
    uint64_t low_swaps=0,low_restores=0,low_compares=0,low_checks=0;
    uint64_t inverse_checks=0,inverse_valid=0,reverse_fields=0;
    uint64_t slip_stable_fields=0,slip_layer_fields=0;
    uint64_t slip_seeded=0,slip_seeded_accepted=0;
    uint64_t slip_comparable=0,slip_stationary=0,slip_restored=0,slip_fused_guides=0;
    std::array<uint64_t,16> slip_base_votes{};
    double slip_cpu_ms=0;
    std::array<uint64_t,16> slip_votes{};
    uint64_t slip_valid=0, slip_changed=0, slip_wide=0, slip_stable=0;
    slipstream::Prediction measure_motion(Dx12Hybrid& dx,Dx12Hybrid::Slot& slot,double stamp) {
        const double before=Dx12QueueTrace::clock_ms();
        auto p=dx.read_motion(slot,stamp,&motion_audit);
        auto& s=*dx.slip;
        ++slip_samples;
        ++slip_votes[p.support];
        if(dx.camera) {
            // A reset or an unmatched interval breaks both dependencies.
            if(s.field.comparable && s.seed_left) {
                ++slip_seeded;
                slip_seeded_accepted+=p.support>=10;
            }
            if(s.seed_left) --s.seed_left;
            ++slip_base_votes[s.field.base_support];
            slip_comparable+=s.field.comparable;
            slip_stationary+=s.field.stationary;
            slip_restored+=s.field.recovered;
            slip_valid+=s.field.valid;
            slip_wide+=s.field.wide;
            slip_stable+=s.field.stable;
            slip_stable_fields+=s.field.stable>=10;
            slip_layer_fields+=s.field.used_layers;
            inverse_checks+=s.field.inverse_checks;
            inverse_valid+=s.field.inverse_valid;
            reverse_fields+=s.field.used_reverse;
        } else for(auto v:s.motion.prior) slip_valid+=v.valid;
        for(int k=0;k<15;++k)
            slip_changed+=s.motion.frames[0][k]!=s.motion.frames[1][k];
        slip_cpu_ms+=Dx12QueueTrace::clock_ms()-before;
        return p;
    }
    // Timing-only DX12 trials. Same successful Presents as capture_clock.
    // Call, locked selection, sequence, source, queue, start, last graph
    // return, publication, take, alignment accepted. All clocks in QPC ms.
    // Followed by the effective NPU cap in Hz and measured cap wait in ms.
    // Period, target selection, requested delay and actual phase wait (ms).
    std::vector<std::array<double,16>> effect_clock;
    // Original selection opportunity before proxy submission and WSI wait.
    std::vector<double> early_selection_ms;
    std::vector<std::array<double,2>> reference_ms; // verification only, map then CPU proxy
    // Available in ordinary session logs without retaining per-frame clocks.
    uint64_t phase_targets=0, phase_delayed=0;
    double phase_wait_ms=0;
    // QPC ms, window frames, window QNN mean, baseline, EMA, watts,
    // AC flag, consecutive hot votes, Hz cap, latest QNN ms, baseline samples.
    std::vector<std::array<double,11>> governor_clock;
    struct OverlapRedrawShadow {
        uint64_t frames=0, own_published=0, earlier_refresh=0, earlier_refresh_ready=0;
        uint64_t draw_retired=0, slot_free=0;
        // [present_ms, source_ms, pub_ms, slot_free_ms, next_refresh_ms, period_ms, next_wgc_ms, retired_at_pub, slot_free]
        std::vector<std::array<double,9>> events;
    } overlap_shadow;
    double seen_callback=0, slot_work_ms=0;
    uint64_t slot_checks=0, slot_wakes=0, slot_prepared=0, slot_offers=0;
    uint64_t staged_pairs=0, staged_used=0;
    int queue_priority=0;
    bool isolated=false;
    int capture_priority=0;
    uint64_t blits=0,plain_draws=0,proxy_only=0;
    AsyncVk::Clocks vk_clocks;
    AsyncVk::Pacing vk_pacing{};
    AsyncVk::ShadowStats shadow{};
    uint64_t direct_bytes=0, resident_draws=0;
    uint64_t vk_checks=0,vk_channels=0,vk_differences=0;
    float vk_worst=0;
    uint64_t vk_frames=0,vk_busy=0,vk_failed=0,vk_rebuilds=0;
    uint64_t overlap_frames=0, dx12_frames=0, dx12_bytes=0, dx12_pressure=0, direct_inputs=0;
    uint64_t frames = 0, submitted = 0, mapped = 0, skipped = 0, stale = 0, unedited = 0;
    uint64_t offers = 0, duplicate = 0, regional = 0, blocked = 0, masked = 0, copies = 0;
    uint64_t checked = 0, mismatches = 0, samples = 0, fallback = 0;
    uint64_t deferred=0, predicted=0, reused=0, settled=0, refinements=0;
    float worst = 0;
    uint64_t camera_attempts=0,camera_fits=0;
    uint64_t faded=0, refined=0, phase_fits=0;
    uint64_t early_offers=0, early_wakes=0;
    uint64_t pack_queries=0, pack_deferred=0, pack_pending=0, pack_resumed=0, pack_retired=0, pack_prepared=0, pack_hits=0;
    double pack_ms=0;
    uint64_t pack_room=0, pack_recovered=0;
    std::vector<std::array<double,3>> pack_wakes;
    uint64_t skipped_proxy_bytes=0;
    uint64_t dx12_grid_uploads=0, dx12_grid_reuses=0, dx12_host_grid_writes=0, identity_align_skips=0;
    uint64_t dx12_inline_step_draws=0;
    std::string reason;
    AsyncVk::DirectStats vk_direct{};
    Json report() const {
        const auto& g=vk_direct.warpGates;
        return {{"vk_warp",{{"copies",vk_direct.warpCopies},{"starts",vk_direct.warpStarts},
                            {"gates",{{"clock",g.clock},{"cadence",g.cadence},{"jitter",g.jitter},
                                      {"arrival",g.arrival},{"delay",g.delay},{"fence",g.fence},
                                      {"warmup",g.warm},{"cooldown",g.cooldown},{"regional",g.regional},
                                      {"draw_wait",g.drawWait},{"deadline",g.deadline},{"warp_wait",g.warping},
                                      {"retirement",g.retirement},{"acquire",g.acquire}}},
                            {"plan",vk_direct.warpPlan},{"timing",vk_direct.warpTiming},
                            {"original",vk_direct.warpRawRows},{"original_wide",vk_direct.warpRawWideRows},
                            {"reasons",vk_direct.warpReasons},{"original_reasons",vk_direct.warpRawReasons},
                            {"field_chances",vk_direct.fieldChances},{"field_deferred",vk_direct.fieldDeferred},
                            {"capture_fields",vk_direct.captureFields},{"capture_guides",vk_direct.captureGuides},{"camera",vk_direct.warpCamera},{"original_camera",vk_direct.warpRawCamera},
                            {"hierarchy",vk_direct.warpWideRows},{"support",vk_direct.warpSupportRows},{"stages",vk_direct.warpStageTiming},{"motion_cooldown",vk_direct.warpMotionCooldown},
                            {"draws",vk_direct.warpDraws},{"queue_probes",vk_direct.warpQueueProbes},{"probe_busy",vk_direct.warpProbeBusy},
                            {"probe_bypass",vk_direct.warpProbeBypass},
                            {"pressure",vk_direct.warpPressure},{"deferred",vk_direct.warpDeferred},
                            {"suitability",vk_direct.warpSuitability},{"unknown",vk_direct.warpUnknown},
                            {"idle_history",vk_direct.warpIdleHistory},{"history_us",vk_direct.warpHistoryUs},
                            {"motion_probes",vk_direct.warpProbes},{"prechecks",vk_direct.warpChecks},{"avoided",vk_direct.warpAvoided},{"audits",vk_direct.warpAudits},
                            {"history_draws",vk_direct.historyDraws},{"history_checks",vk_direct.historyChecks},
                            {"busy",vk_direct.warpBusy},{"late",vk_direct.warpLate},
                            {"static",vk_direct.warpStatic},{"skipped",vk_direct.warpSkipped},
                            {"source",vk_direct.warpSource},{"predictions",vk_direct.predictions},
                            {"compact_pan_error",vk_direct.compactPanError},{"pan_samples",vk_direct.warpSamples},{"pan_held",vk_direct.warpHeldError},
                            {"pan_predicted",vk_direct.warpPredError}}},
                {"vk_dx_stages",vk_direct.dxTiming},
                {"vk_stage_summary",[&]{
                    std::vector<double> prx, flw, rcn, drw;
                    prx.reserve(vk_direct.dxTiming.size());
                    flw.reserve(vk_direct.dxTiming.size());
                    rcn.reserve(vk_direct.dxTiming.size());
                    drw.reserve(vk_direct.dxTiming.size());
                    uint64_t flw_o10 = 0, rcn_o10 = 0, drw_o10 = 0;
                    for (const auto& t : vk_direct.dxTiming) {
                        if (t[0] > 0.0) prx.push_back(t[0]);
                        if (t[1] > 0.0) { flw.push_back(t[1]); if (t[1] > 10.0) ++flw_o10; }
                        if (t[2] > 0.0) { rcn.push_back(t[2]); if (t[2] > 10.0) ++rcn_o10; }
                        if (t[3] > 0.0) { drw.push_back(t[3]); if (t[3] > 10.0) ++drw_o10; }
                    }
                    auto spct = [](std::vector<double>& v, double q) -> double {
                        if (v.empty()) return 0.0;
                        std::sort(v.begin(), v.end());
                        return v[std::min(v.size() - 1, size_t(std::llround(double(v.size() - 1) * q)))];
                    };
                    auto spct_sorted = [](const std::vector<double>& v, double q) -> double {
                        if (v.empty()) return 0.0;
                        return v[std::min(v.size() - 1, size_t(std::llround(double(v.size() - 1) * q)))];
                    };
                    const double prx50 = spct(prx, 0.50), prx95 = spct_sorted(prx, 0.95);
                    const double flw50 = spct(flw, 0.50), flw95 = spct_sorted(flw, 0.95);
                    const double rcn50 = spct(rcn, 0.50), rcn95 = spct_sorted(rcn, 0.95);
                    const double drw50 = spct(drw, 0.50), drw95 = spct_sorted(drw, 0.95);
                    return Json{
                        {"samples", vk_direct.dxTiming.size()},
                        {"proxy_ms_p50", prx50}, {"proxy_ms_p95", prx95},
                        {"flow_ms_p50", flw50}, {"flow_ms_p95", flw95},
                        {"flow_over_10ms_pct", flw.empty() ? 0.0 : (100.0 * double(flw_o10) / double(flw.size()))},
                        {"recon_ms_p50", rcn50}, {"recon_ms_p95", rcn95},
                        {"recon_over_10ms_pct", rcn.empty() ? 0.0 : (100.0 * double(rcn_o10) / double(rcn.size()))},
                        {"draw_ms_p50", drw50}, {"draw_ms_p95", drw95},
                        {"draw_over_10ms_pct", drw.empty() ? 0.0 : (100.0 * double(drw_o10) / double(drw.size()))},
                    };
                }()},
                {"vk_elapsed_ms",vk_direct.elapsedDraw},
                {"vk_gate",{{"host_ms",vk_direct.hostCopyMs},{"grid_reuse",vk_direct.gridReuse},{"grid_writes",vk_direct.gridWrites},
                           {"grid_upload",vk_direct.gridUpload},{"calls",vk_direct.gates},{"wait_ms",vk_direct.gateMs},{"reused",vk_direct.rebound},
                           {"rescued",vk_direct.scanned},{"drained",vk_direct.drained},{"skipped",vk_direct.skipped},
                           {"invalid",vk_direct.clocksInvalid},{"age",vk_direct.inputAge}}},
                {"vk_present",{{"opportunities",vk_direct.opportunities},{"busy",vk_direct.busy},
                               {"timeouts",vk_direct.timedOut},{"synced",vk_direct.synced},
                               {"samples",vk_direct.clocks},{"misses",vk_direct.clockMiss},
                               {"late",vk_direct.late},{"wait_ms",vk_direct.waited},
                               {"sleep_ms",vk_direct.slept},{"period_ms",vk_direct.refreshMs}}},
                {"vk_direct",{{"fence",vk_direct.fence},{"imports",vk_direct.imports},{"frames",vk_direct.frames},
                              {"released",vk_direct.released},{"waits",vk_direct.waits},
                              {"lanes",vk_direct.lanes},{"switches",vk_direct.switches},{"superseded",vk_direct.superseded},{"peak",vk_direct.peak},{"wait_ms",vk_direct.waitMs},{"sem_skipped",vk_direct.semSkipped},{"proxy_piggybacked",vk_direct.proxyPiggybacked},{"proxy_early",vk_direct.proxyEarly}}},
                {"vk_flow",{{"still_tiles",vk_direct.flowStillTiles},{"moved_tiles",vk_direct.flowMovedTiles},
                            {"gave_up_tiles",vk_direct.flowGaveUpTiles},{"catchup_tiles",vk_direct.flowCatchupTiles},
                            {"catchup_waits",vk_direct.flowCatchupWaits},{"catchup_already_ready",vk_direct.flowCatchupAlreadyReady},
                            {"inline_step_draws",vk_direct.flowStepInlineDraws},
                            {"step_gpu_ms_samples",vk_direct.flowStepGpuMs.size()},
                            {"step_gpu_ms_p50",[&]{ auto v=vk_direct.flowStepGpuMs; if(v.empty()) return 0.0; std::sort(v.begin(),v.end()); return v[v.size()/2]; }()},
                            {"step_gpu_ms_p95",[&]{ auto v=vk_direct.flowStepGpuMs; if(v.empty()) return 0.0; std::sort(v.begin(),v.end()); return v[std::min(v.size()-1,size_t(0.95*double(v.size()-1)))]; }()}}},
                {"dx12_queue_ms",queue_rows},{"dx12_priority",queue_priority},
                {"final_draw",{{"standard",final_draw.standard},{"specialized",final_draw.specialized},
                               {"entries",final_draw.entries},{"exits",final_draw.exits}}},
                {"balance",{{"graphics",balance.graphics},{"compute",balance.compute},
                            {"trials",balance.trials},{"kept",balance.kept},{"rejected",balance.rejected},
                            {"quiet",balance.quiet},{"slow",balance.slow},{"resets",balance.resets},
                            {"no_gain",balance.no_gain},{"lost_cadence",balance.lost_cadence},
                            {"extensions",balance.extensions},{"held",balance.held},{"max_hold",balance.max_hold},
                            {"forecasts",balance.forecasts},{"pressure",balance.pressure},{"hits",balance.hits},
                            {"late_slots",balance.late_slots},{"withheld",balance.withheld},
                            {"timeout_exits",balance.timeout_exits},{"initial_wait_ms",balance.initial_wait},
                            {"initial_period_ms",balance.initial_period},
                            {"unavailable",balance.unavailable},{"observations",balance.observations},
                            {"wait_ms",balance.wait_ms}}},
                {"isolated_queue",isolated},{"capture_queue_priority",capture_priority},
                {"blits",blits},{"plain_draws",plain_draws},{"proxy_only",proxy_only},
                {"phase_targets",phase_targets},{"phase_delayed",phase_delayed},{"phase_wait_ms",phase_wait_ms},
                {"slip",{{"protected_reals",protected_reals},{"late_fences",late_fences},{"late_slots",late_slots},
                         {"cap_backoff",cap_backoff},{"nominal_samples",nominal_samples},{"confirmation_retries",confirmation_retries},{"retry_matches",retry_matches},{"retry_calls",retry_calls},{"lens",motion_audit.lens},{"observer_lens",observer_audit.lens},{"rigid_peak",observer_audit.rigid_peak},{"scaled_peak",observer_audit.scaled_peak},{"scaled",observer_audit.scaled},{"live_scaled",motion_audit.scaled},{"depth_tags",depth_tags},{"depth_calls",depth_calls},{"lens_calls",lens_calls},{"lens_indices",lens_indices},{"acceleration",motion_audit.accel},{"tracks",motion_audit.tracks},{"clock_probe",motion_audit.clock},{"region_loss",motion_audit.regions},{"intervals",motion_audit.intervals},{"protected_slots",protected_slots},{"missing_hold",missing_hold},{"prepared_fills",prepared_fills},{"confirmed_fills",confirmed_fills},{"standard_fills",standard_fills},{"layouts",player_layouts},{"sizes",slip_sizes},{"fused",slip_fused},{"calls",slip_calls},{"layer_calls",layer_calls},{"samples",slip_samples},{"supported",slip_supported},
                         {"window",slip_window},{"pending",slip_pending},{"unconfirmed",slip_unconfirmed},{"reserved",reserved},{"reservation_veto",predictive_reject},{"governor",governor_bins},{"draw_cost_veto",cost_veto},{"bypassed",slip_bypass},{"quality_veto",slip_quality},
                         {"before_draw_end",slip_early},{"early_supported",slip_early_valid},{"avoided_wait",slip_saved_wait},
                         {"rejoined",rejoined},{"primed",primed},{"slow_samples",slow_samples},{"power_holds",power_holds},
                         {"degrade_modes",degrade_modes},{"degrade_reasons",degrade_reasons},
                         {"degrade_transitions",degrade_transitions},{"degrade_rejected",degrade_rejected},
                         {"degrade_missed_real",degrade_missed_real},
                         {"degrade_recover_episodes",degrade_recover_episodes},
                         {"degrade_recover_frames",degrade_recover_frames},
                         {"placement_skips",placement_skips},{"placement_good",placement_good},{"placement_bad",placement_bad},{"placement_unknown",placement_unknown},{"warm_samples",slip_warm},{"warm_ms",slip_warm_ms},{"power_veto",slip_power},{"age_veto",slip_age},{"period_veto",slip_period},
                         {"busy",slip_busy},{"preempted",slip_source},{"backoff",slip_quiet},
                         {"eco",slip_eco},{"match_ms",slip_cpu_ms},{"votes",slip_votes},
                         {"seeded",slip_seeded},{"seeded_accepted",slip_seeded_accepted},{"inverse_checks",inverse_checks},{"inverse_valid",inverse_valid},{"reverse_fields",reverse_fields},
                         {"stable_fields",slip_stable_fields},{"layer_fields",slip_layer_fields},{"base_votes",slip_base_votes},{"comparable",slip_comparable},{"stationary",slip_stationary},
                         {"phase_matches",slip_restored},{"fused_guides",slip_fused_guides},
                         {"valid",slip_valid},{"moving",slip_changed},{"wide",slip_wide},{"stable",slip_stable}}},
                {"opportunities",opportunities},{"api_calls",api_calls},{"capture_clock_ms",capture_clock},{"effect_clock_ms",effect_clock},{"early_selection_ms",early_selection_ms},{"governor_clock",governor_clock},{"slot_checks",slot_checks},{"slot_wakes",slot_wakes},
                {"staged_pairs",staged_pairs},{"staged_used",staged_used},
                {"slot_prepared",slot_prepared},{"slot_offers",slot_offers},{"slot_work_ms",slot_work_ms},
                {"submission",{{"checks",window.checks},{"pending",window.pending},{"hot",window.hot},
                               {"delayed",window.delayed},{"splits",window.splits},{"misses",window.misses},
                               {"total_ms",window.total_ms},{"max_ms",window.max_ms}}},
                {"vk_clocks",vk_clocks},{"vk_pacing",{{"bounded",vk_pacing.bounded},{"borrowed",vk_pacing.borrowed},{"forced",vk_pacing.forced},{"gpu_busy",vk_pacing.gpu_busy}}},
                {"shadow",shadow},{"direct_bytes",direct_bytes},{"vk_checks",vk_checks},{"vk_channels",vk_channels},{"vk_differences",vk_differences},{"vk_max_abs",vk_worst},
                {"vulkan_frames",vk_frames},{"vulkan_busy",vk_busy},{"vulkan_failed",vk_failed},{"vulkan_rebuilds",vk_rebuilds},
                {"dx12_frames",dx12_frames},{"dx12_input_bytes",dx12_bytes},{"direct_inputs",direct_inputs},{"dx12_busy",dx12_pressure},{"frames", frames},
                {"skipped_proxy_bytes",skipped_proxy_bytes},{"dx12_grid_uploads",dx12_grid_uploads},{"dx12_grid_reuses",dx12_grid_reuses},
                {"dx12_host_grid_writes",dx12_host_grid_writes},{"identity_align_skips",identity_align_skips},
                {"dx12_flow",{{"inline_step_draws",dx12_inline_step_draws}}},
                {"submitted", submitted},
                {"mapped", mapped},
                {"skipped", skipped},
                {"stale", stale},
                {"faded", faded},
                {"unedited", unedited},
                {"offers", offers},{"low_swaps",low_swaps},{"low_restores",low_restores},
                {"low_compares",low_compares},{"low_checks",low_checks},
                {"deferred",deferred},{"predicted",predicted},{"reused",reused},
                {"settled",settled},{"gpu_refinements",refinements},
                {"early_offers", early_offers},
                {"early_wakes", early_wakes},
                {"fence_pack",{{"queries",pack_queries},{"deferred",pack_deferred},{"pending",pack_pending},{"resumed",pack_resumed},{"retired",pack_retired},
                               {"prepared",pack_prepared},{"hits",pack_hits},{"ms",pack_ms},
                               {"room_4ms",pack_room},{"recovered_4ms",pack_recovered},{"wakes",pack_wakes}}},
                {"duplicate", duplicate},
                {"regional_recoveries", regional},
                {"pan_refinements", refined},
                {"pan_phase_fits", phase_fits},{"camera_attempts",camera_attempts},{"camera_fits",camera_fits},
                {"regional_rejects", blocked},
                {"masked_cells", masked},
                {"local_copies", copies},
                {"reference_ms",reference_ms},{"checked_pairs", checked},
                {"different", mismatches},
                {"samples", samples},
                {"max_abs_error", worst},
                {"cpu_frames", fallback},
                {"overlap_redraw_shadow",{
                    {"frames",overlap_shadow.frames},
                    {"own_published",overlap_shadow.own_published},
                    {"earlier_refresh",overlap_shadow.earlier_refresh},
                    {"earlier_refresh_ready",overlap_shadow.earlier_refresh_ready},
                    {"draw_retired",overlap_shadow.draw_retired},
                    {"slot_free",overlap_shadow.slot_free},
                    {"events",overlap_shadow.events}}},
                {"reason", reason}};
    }
};

struct LiveHybrid {
    using Tex = ComPtr<ID3D11Texture2D>;
    using View = ComPtr<ID3D11ShaderResourceView>;
    using Target = ComPtr<ID3D11RenderTargetView>;
    static constexpr auto format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    DXGI_FORMAT output_fmt = format;
    int grid1_w = 320, grid1_h = 192, grid2_w = 384, grid2_h = 224;
    int compact_w = 384, compact_h = 416, flow_w = 24, flow_h = 14;
    bool has_first() const { return grid1_w > 0 && grid1_h > 0; }
    bool is_hdr() const { return output_fmt == DXGI_FORMAT_R16G16B16A16_FLOAT; }
    bool matches_layout(int g1w, int g1h, int g2w, int g2h, DXGI_FORMAT fmt) const {
        return grid1_w == g1w && grid1_h == g1h && grid2_w == g2w && grid2_h == g2h && output_fmt == fmt;
    }
    struct Slot {
        Tex input, control;
        ComPtr<ID3D11Query> event;
        double stamp = 0, lead = -1, motion_stamp = 0;
        uint64_t capture_seq = 0;
        bool worker=false;
    };
    struct Settings {
        int width, height, out_width, out_height, action, hdr;
        float white;
        int rounded;
    };
    struct Alignment {
        float dx, dy, gain, age;
        int cx, cy, lock, regional;
    };
    struct Grid {
        Tex texture;
        View view;
        std::vector<__fp16> data;
    };
    Dx12Hybrid* dx=nullptr;
    AsyncVk* vk=nullptr;
    int vk_slot=-1;
    uint64_t vk_capture_seq=0;
    uint64_t vk_last_polled_seq=0;
    std::function<void(int slot_idx, const void* grid2_rgba16f, size_t row_pitch,
                       int gw, int gh, uint64_t capture_seq, double stamp_ms)> on_vk_step_frame;
    hexen::vk_ion::SlotToken last_ion_token{};
    std::array<hexen::vk_ion::SlotToken,3> vk_ion_tokens{};
    bool direct_pack=false;
    Tex reference,reference_read;
    Target reference_target;
    bool compare_output=false;
    Alignment checkPose{};
    int checkAction=0,checkSplit=0,checkX=0;
    ID3D11Device* device;
    ID3D11DeviceContext* ctx;
    HybridStats& stats;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11Buffer> params, alignment, grid_view, fovea_buf;
    Tex compact, owned, flow;
    Target flow_target;
    View flow_view;
    double sampled_at=0,dx_lead=-1;
    bool capture(ID3D11Texture2D* input,double stamp,double capture_lead,Dx12Hybrid::Lease* lease=nullptr,double motion_stamp=0) {
        if(vk) {
            compare_output=verify && (stats.vk_frames%31==0);
            AsyncVk::MakeGrid makeGrid;
            vk->inputWhite=white;
            if(vk->captureProxy && !vk->trial.dxCompute) {
                makeGrid=[&](ID3D11RenderTargetView* target,ID3D11Texture2D* grid) {
                    Target dest=target;
                    // WRL operator& clears a ComPtr for an out parameter.
                    sample(input,stamp,capture_lead,std::addressof(dest));
                    // Only diagnostics need a D3D11 view after external release.
                    if(compare_output) ctx->CopyResource(compact.Get(),grid);
                };
            } else if(compare_output) sample(input,stamp,capture_lead);
            AsyncVk::ReferenceSlots referenceSlots{};
            if(verify) for(int i=0;i<3;++i) referenceSlots[i]=ring[i].control.Get();
            vk_slot=vk->capture(input,cx,cy,verify?&referenceSlots:nullptr,makeGrid);
            if(vk_slot<0) { ++stats.vk_busy; return false; }
            ring[vk_slot].stamp=0;
            sampled_at=stamp;
            dx_lead=capture_lead;
            if(!vk->direct) ++stats.copies;
            return true;
        }
        if(!dx) { sample(input,stamp,capture_lead); return true; }
        UINT keep=0, consumed=0;
        if(dx->player_warp && dx->slip && !dx->legacy_slots) {
            if(dx->slip->last_real_slot>=0) keep|=1u<<dx->slip->last_real_slot;
            if(reference_slot>=0) keep|=1u<<reference_slot;
            for(UINT i=0;i<dx->slots;++i) if(!ring[i].stamp) consumed|=1u<<i;
        }
        if(!dx->begin(input,cx,cy,lease,keep,consumed)) {++stats.dx12_pressure;return false;}
        if(dx->used_spare) ++stats.protected_slots;
        // begin() selects the slot but does not write its compact readback.
        // Recover the reference only if this slot will be overwritten before
        // the next pickup. Never keep a lease or block a slot for history.
        if(dx->pending==reference_slot) restore_first();
        if(dx->pending==latest_slot) latest_slot=-1;
        // Discard unread history only for the retired slot we just acquired.
        ring[dx->pending].stamp=0;
        // WGC timestamps can lead the CPU clock. Preserve their relative
        // spacing for motion without claiming a negative capture latency.
        ring[dx->pending].motion_stamp=motion_stamp;
        if(dx->witness) {
            dx->ring[dx->pending].opportunity=int(stats.opportunities.size());
            stats.opportunities.emplace_back();
        }
        if(dx->split_proxy)
            dx->render(nullptr,Settings{width,height,width,height,0,is_hdr()?1:0,is_hdr()?white:1.f,1},
                       Alignment{},false,false,nullptr,nullptr,true);
        sampled_at=stamp;
        dx_lead=capture_lead;
        if (dx->interop) ++stats.direct_inputs;
        else {
            ++stats.copies;
            stats.dx12_bytes+=uint64_t(width)*height*(is_hdr()?8u:4u);
        }
        return true;
    }
    Target compact_target;
    View compact_view, owned_view, source;
    Grid guide, edit;
    Slot ring[3];
    ComPtr<IDXGIDevice2> wake_queue;
    HANDLE wake = nullptr;
    void enable_wake() {
        if (!wake && SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&wake_queue))))
            wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }
    ~LiveHybrid() { if (wake) CloseHandle(wake); }
    LiveHybrid(const LiveHybrid&) = delete;
    LiveHybrid& operator=(const LiveHybrid&) = delete;
    hexen::RegionGuard guard;
    hexen::EffectClock cadence;
    hexen::EffectPredictor predictor;
    double predicted_at=0, uploaded_prediction=0;
    const std::vector<float>* generated=nullptr;
    bool awaiting_settle=false;
    std::vector<float> first, second, check1, check2, tune_scratch;
    bool transfer_low=false,check_low=false,transfer_on_hold=false;
    int latest_slot=-1,reference_slot=-1;
    uint64_t reference_proxy=0;
    std::vector<float> low_oracle;
    hexen::ProxyStage staged;
    int width = 0, height = 0, cx = 0, cy = 0, preset = -1, family = -1;
    uint64_t generation = 0, grid_version = 0;
    overlay_extras::ImageTuning uploaded_image{};
    foveated::GpuWarp active_fovea{};
    void set_foveation(const foveated::GpuWarp& w) {
        if (dx) dx->set_foveation(w);
        if (vk) vk->set_foveation(w);
        if (fovea_buf && !(w == active_fovea))
            ctx->UpdateSubresource(fovea_buf.Get(), 0, nullptr, &w, 0, 0);
        active_fovea = w;
    }
    float white = 0;
    bool verify = false, ready = false, offered = false, worker_owned=false;
    bool gpu_antiflicker = false;
    hexen::antiflicker::TimeEditFilter edit_filter;
    double last = 0, lead = -1, stable_since = 0;
    double uploaded = 0;
    bool was_local = false;
    // Reserve only an idle, non-current upload pair. Keep it unversioned
    // until the ordinary draw independently selects this exact publication.
    static inline void pack_four(const float* edit_rgb, const float* guide_rgb, float16x4_t alpha,
                                 __fp16* packed_edit, __fp16* packed_guide) {
        auto ed=vld3q_f32(edit_rgb);
        auto gd=vld3q_f32(guide_rgb);
        float16x4x4_t a{}, b{};
        for(int k=0;k<3;++k) {
            a.val[k]=vcvt_f16_f32(ed.val[k]);
            b.val[k]=vcvt_f16_f32(gd.val[k]);
        }
        b.val[3]=alpha;
        vst4_f16(packed_edit,a);
        vst4_f16(packed_guide,b);
    }
    hexen::FencePackWindow pack_window;
    int staged_pair=-1;
    uint64_t staged_seq=0;
    double staged_capture=0;
    std::weak_ptr<const universal_teacher::PublishedEffect> staged_effect;
    void stage_pair(const std::shared_ptr<const universal_teacher::PublishedEffect>& effect) {
        const size_t cells=size_t(grid2_w)*grid2_h;
        if(gpu_antiflicker || !dx || !dx->grid_ring || dx->host_grid || dx->grid_pitch!=UINT(grid2_w*8) ||
           cells%4 || effect->edit.size()!=3*cells || effect->proxy.size()!=3*cells) return;
        const int previous=dx->active_pair;
        BYTE* dst=dx->pack_target(0,true);
        if(!dst) return;
        staged_pair=dx->active_pair;
        dx->active_pair=previous;
        // The publication pool can recycle an object without destroying it.
        staged_seq=effect->source_seq;
        staged_capture=effect->capture_ms;
        staged_effect=effect;
        const double start=now_ms();
        auto* e=reinterpret_cast<__fp16*>(dst);
        auto* g=reinterpret_cast<__fp16*>(dst+dx->grid_bytes);
        for(size_t pos=0;pos<cells;pos+=4) {
            pack_four(effect->edit.data()+pos*3,effect->proxy.data()+pos*3,
                      vdup_n_f16(1.f),e+pos*4,g+pos*4);
        }
        ++stats.pack_prepared;
        stats.pack_ms+=now_ms()-start;
    }
    double last_mask_stamp = 0;

    Tex texture(int w, int h, UINT binding = 0, DXGI_FORMAT fmt = format) {
        D3D11_TEXTURE2D_DESC d{};
        d.Width = w;
        d.Height = h;
        d.MipLevels = d.ArraySize = d.SampleDesc.Count = 1;
        d.Format = fmt;
        d.BindFlags = binding;
        if (!binding) {
            d.Usage = D3D11_USAGE_STAGING;
            d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        }
        Tex t;
        hr_check(device->CreateTexture2D(&d, nullptr, &t), "Hybrid texture");
        return t;
    }
    void init_grid(Grid& grid) {
        grid.texture = texture(grid2_w, grid2_h, D3D11_BIND_SHADER_RESOURCE);
        hr_check(device->CreateShaderResourceView(grid.texture.Get(), nullptr, &grid.view), "Hybrid grid");
        grid.data.resize(size_t(grid2_w) * grid2_h * 4);
    }
    struct Shaders {
        ComPtr<ID3D11VertexShader> vs;
        ComPtr<ID3D11PixelShader> ps;
    };
    static std::pair<ComPtr<ID3DBlob>,ComPtr<ID3DBlob>> bytecode(ComPtr<ID3DBlob>* cs=nullptr,ComPtr<ID3DBlob>* resolve=nullptr,ComPtr<ID3DBlob>* final_ps=nullptr,bool uma_proxy=false,bool compact_g2_only=false,bool area_proxy=false,bool wide_refine=false,ComPtr<ID3DBlob>* area_mid=nullptr,bool slip=false,ComPtr<ID3DBlob>* camera_ps=nullptr,bool cubic=false,ComPtr<ID3DBlob>* hold_cs=nullptr,bool draw_fit=false,bool resident_guide=false,bool sync_draw=false,bool linear_edit=false,ComPtr<ID3DBlob>* flow_cs=nullptr,ComPtr<ID3DBlob>* flow_catchup_cs=nullptr) {
        // Leave the CPU player usable on systems without the shader compiler.
        // Returned blobs keep their COM vtables in the compiler module.
        static HMODULE dll = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!dll)
            throw std::runtime_error("No system D3DCompiler 47");
        auto compile = reinterpret_cast<decltype(&D3DCompile)>(GetProcAddress(dll, "D3DCompile"));
        if (!compile)
            throw std::runtime_error("No D3DCompile");
        auto build = [&](const char* entry, const char* profile,bool projected=false,bool is_hold=false,bool is_catchup=false) {
            const bool is_cs = profile[0]=='c';
            std::vector<D3D_SHADER_MACRO> defines;
            defines.push_back({"HEXEN_LIVE", "1"});
            const bool reconstruction=profile[0]=='p' || (resident_guide && !std::strcmp(entry,"csResolve"));
            if (resident_guide && reconstruction) defines.push_back({"HEXEN_MATCHED_GUIDE", "1"});
            if (linear_edit && reconstruction) defines.push_back({"HEXEN_SYNC_LINEAR", "1"});
            if (sync_draw && reconstruction) defines.push_back({"HEXEN_SYNC_DRAW", "1"});
            if (draw_fit && !projected && reconstruction) defines.push_back({"HEXEN_DRAW_FIT", "1"});
            if (is_cs && !is_hold) defines.push_back({"HEXEN_COMPUTE_PROXY", "1"});
            if (is_cs && !is_hold && uma_proxy) defines.push_back({"HEXEN_UMA_PROXY", "1"});
            if (is_cs && resident_guide && uma_proxy && !compact_g2_only)
                defines.push_back({"HEXEN_ADAPT_INPUT", "1"});
            if (is_cs && !is_hold && compact_g2_only) defines.push_back({"HEXEN_COMPACT_G2_ONLY", "1"});
            if (area_proxy && !is_hold) defines.push_back({"HEXEN_AREA_PROXY", "1"});
            if (is_catchup) defines.push_back({"HEXEN_FLOW_CATCHUP", "1"});
            // Keep projection branches and the larger register footprint off
            // the real reconstruction. Only the extra draw uses the field.
            const bool camera=camera_ps && (is_cs || projected || is_hold);
            if (camera) defines.push_back({"HEXEN_SLIP_CAMERA", "1"});
            if (is_hold) defines.push_back({"HEXEN_HOLD_MASK_CS", "1"});
            if (projected && cubic) defines.push_back({"HEXEN_GROUND_CUBIC", "1"});
            if (slip && (!camera_ps || camera) && !is_hold) defines.push_back({"HEXEN_SLIP", "1"});
            if (wide_refine && !is_hold) defines.push_back({"HEXEN_WIDE_REFINE", "1"});
            defines.push_back({nullptr, nullptr});
            std::string cache_key = std::string(entry) + "|" + profile;
            for (size_t di = 0; di + 1 < defines.size(); ++di) {
                cache_key.push_back('|');
                cache_key += defines[di].Name;
            }
            static std::mutex cache_mu;
            static std::unordered_map<std::string, ComPtr<ID3DBlob>> blob_cache;
            {
                std::lock_guard<std::mutex> lk(cache_mu);
                auto it = blob_cache.find(cache_key);
                if (it != blob_cache.end() && it->second) return it->second;
            }
            ComPtr<ID3DBlob> shader, error;
            HRESULT hr = compile(
                hexen::gpu::shaders, sizeof(hexen::gpu::shaders) - 1, nullptr, defines.data(), nullptr, entry, profile,
                D3DCOMPILE_IEEE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &shader, &error);
            if (FAILED(hr) && error)
                throw std::runtime_error((char*)error->GetBufferPointer());
            hr_check(hr, "Hybrid shader compile");
            {
                std::lock_guard<std::mutex> lk(cache_mu);
                blob_cache[cache_key] = shader;
            }
            return shader;
        };
        auto v = build("vs", "vs_5_0"), p = build("ps", "ps_5_0");
        if (camera_ps) *camera_ps=build("ps","ps_5_0",true);
        if (hold_cs && camera_ps) *hold_cs=build("csHoldMask","cs_5_0",false,true);
        if (cs) *cs=build("csProxy","cs_5_0");
        if (area_mid && area_proxy) *area_mid=build("csAreaMid","cs_5_0");
        if (final_ps) *final_ps=build("psFinal","ps_5_0");
        if (resolve) *resolve=build("csResolve","cs_5_0");
        if (flow_cs) *flow_cs=build("csFlow","cs_5_0");
        if (flow_catchup_cs) *flow_catchup_cs=build("csFlowCatchup","cs_5_0",false,false,true);
        return {v,p};
    }
    void compile_shaders() {
        auto [v,p]=bytecode();
        hr_check(device->CreateVertexShader(v->GetBufferPointer(), v->GetBufferSize(), nullptr, &vs),
                 "Hybrid VS");
        hr_check(device->CreatePixelShader(p->GetBufferPointer(), p->GetBufferSize(), nullptr, &ps),
                 "Hybrid PS");
    }
    LiveHybrid(ID3D11Device* dev, ID3D11DeviceContext* c, HybridStats& counters, bool check,
               Shaders* cache=nullptr, Dx12Hybrid* renderer=nullptr,
               int g1_w=320, int g1_h=192, int g2_w=384, int g2_h=224, DXGI_FORMAT out_fmt=format, AsyncVk* vulkan=nullptr)
        : device(dev), ctx(c), stats(counters), verify(check) {
        dx=renderer; vk=vulkan;
        if (dx) {
            g1_w = int(dx->grid1_w); g1_h = int(dx->grid1_h);
            g2_w = int(dx->grid2_w); g2_h = int(dx->grid2_h);
            out_fmt = dx->fmt;
        }
        output_fmt = out_fmt;
        grid1_w = g1_w; grid1_h = g1_h;
        grid2_w = g2_w; grid2_h = g2_h;
        compact_w = std::max(grid1_w, grid2_w);
        compact_h = grid1_h + grid2_h;
        flow_w = (grid2_w + 15) / 16;
        flow_h = (grid2_h + 15) / 16;
        if (grid2_w <= 0 || grid2_h <= 0 || (grid2_w % 8) || (has_first() && (grid1_w <= 0 || grid1_h <= 0 || (grid1_w % 8))))
            throw std::runtime_error("Hybrid grid dimensions must be 8-aligned");
        // Matched inputs go straight to engine scratch. Pixel audits
        // populate first/second explicitly, only on the audited frames.
        if (dx && dx->resident_guide) return;
        if (dx || (vk && !verify && (!vk->captureProxy || vk->trial.dxCompute))) {
            if (has_first()) first.resize(size_t(grid1_w) * grid1_h * 3);
            second.resize(size_t(grid2_w) * grid2_h * 3);
            guide.data.resize(size_t(grid2_w) * grid2_h * 4);
            edit.data.resize(size_t(grid2_w) * grid2_h * 4);
            return;
        }
        if (cache && cache->vs && cache->ps) {
            vs=cache->vs;
            ps=cache->ps;
        } else {
            compile_shaders();
            if (cache) *cache={vs,ps};
        }
        static_assert(sizeof(Settings) == 32 && sizeof(Alignment) == 32);
        D3D11_BUFFER_DESC b{};
        b.ByteWidth = 32;
        b.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        hr_check(device->CreateBuffer(&b, nullptr, &params), "Hybrid parameters");
        hr_check(device->CreateBuffer(&b, nullptr, &alignment), "Hybrid alignment");
        hr_check(device->CreateBuffer(&b, nullptr, &grid_view), "Hybrid grid view");
        b.ByteWidth = sizeof(foveated::GpuWarp);
        hr_check(device->CreateBuffer(&b, nullptr, &fovea_buf), "Hybrid fovea");
        ctx->UpdateSubresource(fovea_buf.Get(), 0, nullptr, &active_fovea, 0, 0);
        compact = texture(compact_w, compact_h, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
        hr_check(device->CreateRenderTargetView(compact.Get(), nullptr, &compact_target),
                 "Hybrid proxy target");
        hr_check(device->CreateShaderResourceView(compact.Get(), nullptr, &compact_view), "Hybrid proxy SRV");
        flow = texture(flow_w, flow_h, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
        hr_check(device->CreateRenderTargetView(flow.Get(),nullptr,&flow_target),"Hybrid motion target");
        hr_check(device->CreateShaderResourceView(flow.Get(),nullptr,&flow_view),"Hybrid motion view");
        init_grid(guide);
        init_grid(edit);
        for (auto& slot : ring) {
            slot.input = texture(compact_w, compact_h);
            D3D11_QUERY_DESC desc{D3D11_QUERY_EVENT, 0};
            hr_check(device->CreateQuery(&desc, &slot.event), "Hybrid readiness");
        }
        if (has_first()) first.resize(size_t(grid1_w) * grid1_h * 3);
        second.resize(size_t(grid2_w) * grid2_h * 3);
    }
    bool matches(int w, int h, int x, int y, int index, int model, uint64_t gen, float scale) const {
        const float eff_scale = is_hdr() ? scale : 1.f;
        return width == w && height == h && x == cx && y == cy && preset == index && family == model &&
               gen == generation && white == eff_scale;
    }
    void configure(int w, int h, int x, int y, int index, int model, uint64_t gen, float scale) {
        width = w;
        height = h;
        cx = x;
        cy = y;
        preset = index;
        family = model;
        generation = gen;
        white = is_hdr() ? scale : 1.f;
        last = uploaded = last_mask_stamp = 0;
        uploaded_image = {};
        worker_owned = offered = ready = awaiting_settle = false;
        latest_slot=reference_slot=-1;
        low_oracle.clear();
        if (dx) dx->invalidate_grids();
        if(vk && verify) {
            reference=texture(w,h,D3D11_BIND_RENDER_TARGET);
            reference_read=texture(w,h);
            hr_check(device->CreateRenderTargetView(reference.Get(),nullptr,reference_target.ReleaseAndGetAddressOf()),
                     "Vulkan parity target");
        }
        cadence={}; predictor.clear();
        edit_filter.reset();
        generated=nullptr;
        sampled_at=stable_since=uploaded_prediction=predicted_at=0;
        owned.Reset();
        owned_view.Reset();
        for (auto& slot : ring) {
            slot.stamp = 0;
            slot.capture_seq = 0;
            if (verify)
                slot.control = texture(w, h, 0, output_fmt);
        }
        vk_capture_seq = 0;
        vk_last_polled_seq = 0;
    }
    void draw(Target& target, int action, Alignment a, int split_mode = 0, int split_x = 0) {
        int w = action == 1 ? compact_w : width, h = action == 1 ? compact_h : height;
        if (action==2) { w=flow_w; h=flow_h; }
        const int hdr_flag = is_hdr() ? 1 : 0;
        const float hdr_white = is_hdr() ? white : 1.f;
        Settings s{width, height, w, h, action, hdr_flag, hdr_white, 1};
        Dx12Hybrid::GridView gv{grid1_w, grid1_h, grid2_w, grid2_h, split_x, split_mode, 0, 0};
        ctx->UpdateSubresource(params.Get(), 0, nullptr, &s, 0, 0);
        ctx->UpdateSubresource(alignment.Get(), 0, nullptr, &a, 0, 0);
        ctx->UpdateSubresource(grid_view.Get(), 0, nullptr, &gv, 0, 0);
        ID3D11Buffer* cb[] = {params.Get(), alignment.Get(), grid_view.Get()};
        ctx->PSSetConstantBuffers(0, 3, cb);
        if (fovea_buf) ctx->PSSetConstantBuffers(4, 1, fovea_buf.GetAddressOf());
        ctx->OMSetRenderTargets(1, target.GetAddressOf(), nullptr);
        D3D11_VIEWPORT vp{0, 0, float(w), float(h + (action == 1 || action == 2 ? 0 : 2)), 0, 1};
        ctx->RSSetViewports(1, &vp);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(vs.Get(), nullptr, 0);
        ctx->PSSetShader(ps.Get(), nullptr, 0);
        ID3D11ShaderResourceView* inputs[] = {source.Get(), edit.view.Get(), guide.view.Get(),
                                              action == 1 ? nullptr : compact_view.Get(),
                                              action == 7 ? flow_view.Get() : nullptr};
        ctx->PSSetShaderResources(0, 5, inputs);
        ctx->Draw(3, 0);
        ID3D11ShaderResourceView* clear[5]{};
        ctx->PSSetShaderResources(0, 5, clear);
        ctx->OMSetRenderTargets(0, nullptr, nullptr);
    }
    void sample(ID3D11Texture2D* input, double stamp, double capture_lead, Target* dest=nullptr) {
        sampled_at=stamp;
        source.Reset();
        D3D11_TEXTURE2D_DESC desc{};
        input->GetDesc(&desc);
        D3D11_BOX box{UINT(cx), UINT(cy), 0, UINT(cx + width), UINT(cy + height), 1};
        // The verification reference may draw after external ownership
        // transfer. Give only that diagnostic draw an independent source.
        const bool private_reference=vk && vk->direct && compare_output;
        if (private_reference || !(desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) ||
            FAILED(device->CreateShaderResourceView(input, nullptr, &source))) {
            if(vk && vk->direct && !private_reference)
                throw std::runtime_error("Zero-copy WGC input is not shader readable");
            if (!owned) {
                owned = texture(width, height, D3D11_BIND_SHADER_RESOURCE, output_fmt);
                hr_check(device->CreateShaderResourceView(owned.Get(), nullptr, &owned_view),
                         "Hybrid source view");
            }
            ctx->CopySubresourceRegion(owned.Get(), 0, 0, 0, 0, input, 0, &box);
            source = owned_view;
            ++stats.copies;
        }
        bool cropped = dx || source.Get() == owned_view.Get();
        if(dest && !dest->Get()) throw std::runtime_error("Missing capture target");
        if(vk && vk->trial.fieldBox) return; // Verification replays the completed box grid.
        draw(dest ? *dest : compact_target, 1, {0, 0, 0, 0, cropped ? 0 : cx, cropped ? 0 : cy, 0, 0});
        if(vk) {
            if(!compare_output) source.Reset();
            return; // The renderer queues the compact handoff before releasing WGC.
        }
        for (auto& slot : ring)
            if (!slot.stamp) {
                ctx->CopyResource(slot.input.Get(), compact.Get());
                if (verify)
                    ctx->CopySubresourceRegion(slot.control.Get(), 0, 0, 0, 0, input, 0, &box);
                ctx->End(slot.event.Get());
                // This event is just a hint. A late notification can never
                // authorize a map, which still requires the slot's query.
                if (wake && wake_queue && FAILED(wake_queue->EnqueueSetEvent(wake)))
                    wake_queue.Reset();
                slot.stamp = stamp;
                slot.lead = capture_lead;
                ++stats.submitted;
                return;
            }
        ++stats.skipped;
    }
    // Nonblocking, newest-ready handoff. Discard earlier completions only
    // after the current slot is mapped. Leave late slots alone.
    // Row padding belongs to the larger grid. Widths are validated in the
    // constructor. Both the presenter and timeline worker use the same lanes.
#ifdef HEXEN_VK_PRIME
    // Verification only. Sample the exact source footprint on a sparse grid,
    // including padded edges. Do not compare an area integral to four taps.
    void verifyBox(const D3D11_MAPPED_SUBRESOURCE& m,int gw,int gh,const std::vector<float>& grid){
        int fw=std::min(gw,(width*gh+height/2)/height);
        int fh=std::min(gh,(height*gw+width/2)/width);
        for(int y=0;y<gh+16;y+=17) for(int x=0;x<gw+16;x+=17){
            int i=std::min(gw-1,x),j=std::min(gh-1,y);
            int l=std::clamp(i-(gw-fw)/2,0,fw-1)*width;
            int t=std::clamp(j-(gh-fh)/2,0,fh-1)*height;
            double rgb[3]{};
            for(int v=t/fh;v*fh<t+height;++v){
                auto row=reinterpret_cast<const __fp16*>(static_cast<const BYTE*>(m.pData)+size_t(v)*m.RowPitch);
                int dy=std::min(t+height,(v+1)*fh)-std::max(t,v*fh);
                for(int u=l/fw;u*fw<l+width;++u){
                    int dx=std::min(l+width,(u+1)*fw)-std::max(l,u*fw);
                    for(int c=0;c<3;c++) rgb[c]+=double(row[u*4+c])*dx*dy;
                }
            }
            for(int c=0;c<3;c++){
                double value=std::max(0.,rgb[c]/(width*height)/white);
                double k=std::min(value,1.-.0625/std::max(value-.5,.25));
                double reference=std::min(12.92*k,1.138*std::sqrt(k)-.138*k);
                double diff=std::abs(reference-grid[(j*gw+i)*3+c]);
                if(!std::isfinite(diff)) diff=1.;
                stats.mismatches+=diff>.004;
                stats.worst=std::max(stats.worst,decltype(stats.worst)(diff));
                ++stats.samples;
            }
        }
    }
#endif
    // The private capture or lease belongs to this slot until the second command
    // list retires. Never poll a different slot or reuse a previous edit.
    uint64_t matched_source=0, matched_fence=0, packed_source=0;
    bool packed_upload=false;
    bool legacy_hud=false;
    void await_matched(uint64_t id,const Dx12Hybrid::Lease& lease,
                       std::vector<float>& low,std::vector<float>& high) {
        if(!dx || dx->pending<0 || !id || !dx->split_proxy ||
            (dx->interop && (lease.owner!=dx || lease.slot!=&dx->ring[dx->pending])))
            throw std::runtime_error("No matched input");
        auto& slot=dx->ring[dx->pending];
        if(!slot.proxy || slot.proxy!=dx->serial)
            throw std::runtime_error("Wrong matched proxy slot");
        if(!dx->motion_ready(slot)) {
            if(!wake) wake=CreateEventW(nullptr,FALSE,FALSE,nullptr);
            if(!wake || !ResetEvent(wake) ||
               FAILED(dx->proxy_fence(dx->pending)->SetEventOnCompletion(slot.proxy,wake)) ||
               WaitForSingleObject(wake,500)!=WAIT_OBJECT_0 || !dx->motion_ready(slot))
                throw std::runtime_error("Matched proxy fence timed out");
        }
        bool same=false;
        if(has_first()) {
            low.resize(size_t(grid1_w)*grid1_h*3);
            unpack(slot.mapped,dx->compact_pitch,grid1_w,grid1_h,low.data(),same);
        }
        auto& output=has_first()?high:low;
        output.resize(size_t(grid2_w)*grid2_h*3);
        unpack(static_cast<const BYTE*>(slot.mapped)+size_t(grid1_h)*dx->compact_pitch,
               dx->compact_pitch,grid2_w,grid2_h,output.data(),same);
        matched_fence=slot.proxy;
        matched_source=id;
        last=sampled_at;
        ++stats.mapped;
    }
    void queue_matched(IDXGISwapChain1* chain,uint64_t id,double stamp,float scale,bool hud,
                       Dx12Hybrid::EditGate& gate, int lock_mode = 0, bool continuous = false) {
        if(!dx || !dx->resident_guide || dx->pending<0 || !id || id!=matched_source ||
           stamp!=sampled_at || dx->serial!=matched_fence || gate.slot)
            throw std::runtime_error("No matched draw to queue");
        auto& s=dx->ring[dx->pending];
        if(!s.write || s.proxy!=matched_fence || !dx->motion_ready(s))
            throw std::runtime_error("Matched proxy is not ready");
        if(!dx->edits_ready)
            Dx12Hybrid::check(dx->dev->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&dx->edits_ready)),
                              "matched CPU fence");
        gate.slot=&s;
        gate.source=id;
        gate.ticket=matched_fence;
        gate.bytes=dx->grid_bytes;
        gate.fence=dx->edits_ready.Get();
        const int reg = (hud ? 2 : 0) | (continuous ? 8 : 0) | ((hud && legacy_hud) ? 32 : 0);
        dx->render(chain,Settings{width,height,width,height,0,is_hdr()?1:0,is_hdr()?white:1.f,1},
                   Alignment{0,0,scale,1,0,0,lock_mode,reg},true,false,
                   s.write,nullptr,false,nullptr,++grid_version,0,0,&gate);
    }
    void pack_matched(const std::vector<float>& rgb,const std::vector<float>& proxy,bool upload,
                      const Dx12Hybrid::EditGate& gate) {
        const size_t cells=size_t(grid2_w)*grid2_h;
        if(rgb.size()!=cells*3 || proxy.size()!=cells*3 ||
           ((!dx || !dx->resident_guide) && (edit.data.size()!=4*cells || guide.data.size()!=4*cells)))
            throw std::runtime_error("Wrong matched correction size");
        if(!dx || !matched_source || (gate.slot ?
           (!gate.fence || gate.source!=matched_source || gate.ticket!=matched_fence ||
            dx->serial!=matched_fence+1 || gate.slot->done!=dx->serial || dx->pending>=0) :
           (dx->pending<0 || dx->serial!=matched_fence)))
            throw std::runtime_error("Missing matched upload slot");
        // begin() already retired its last draw. This frame's proxy never
        // reads these upload bytes. Preserve padding on narrower grids.
        BYTE* dst=gate.slot ? gate.slot->write : dx->ring[dx->pending].write;
        packed_upload=upload && dst && !dx->grid_ring && dx->grid_pitch==UINT(grid2_w)*8u;
        auto* e=packed_upload?reinterpret_cast<__fp16*>(dst):edit.data.data();
        if(dx->resident_guide) {
            if(!packed_upload) throw std::runtime_error("Missing matched edit upload");
            for(size_t i=0;i<cells;i+=4) {
                const auto v=vld3q_f32(rgb.data()+3*i);
                float16x4x4_t out{};
                for(int c=0;c<3;c++) out.val[c]=vcvt_f16_f32(v.val[c]);
                vst4_f16(e+4*i,out);
            }
        } else {
            auto* g=packed_upload?reinterpret_cast<__fp16*>(dst+dx->grid_bytes):guide.data.data();
            for(size_t i=0;i<cells;i+=4)
                pack_four(rgb.data()+3*i,proxy.data()+3*i,vdup_n_f16(1.f),e+4*i,g+4*i);
        }
        packed_source=matched_source;
    }
    void finish_matched(uint64_t id,double stamp,const Dx12Hybrid::EditGate& gate) {
        if(!dx || !gate.slot || gate.fence || !gate.published || id!=gate.source ||
           id!=packed_source || stamp!=sampled_at || !packed_upload ||
           gate.slot->done!=dx->serial || dx->serial!=matched_fence+1)
            throw std::runtime_error("Unpublished matched draw");
        count_matched(true,true);
    }
    void draw_matched(IDXGISwapChain1* chain,uint64_t id,double stamp,float scale,bool hud,bool corrected) {
        if(!dx || dx->pending<0 || !matched_source || id!=matched_source || stamp!=sampled_at ||
           dx->serial!=matched_fence || dx->ring[dx->pending].proxy!=matched_fence ||
           (corrected && packed_source!=id))
            throw std::runtime_error("Stale matched correction");
        const BYTE* slot=corrected && packed_upload ? dx->ring[dx->pending].write : nullptr;
        const void* e=slot ? slot : static_cast<const void*>(edit.data.data());
        const void* g=slot && !dx->resident_guide ? slot+dx->grid_bytes : static_cast<const void*>(guide.data.data());
        dx->render(chain,Settings{width,height,width,height,0,is_hdr()?1:0,is_hdr()?white:1.f,1},
                   Alignment{0,0,scale,1,0,0,0,(hud?2:0)|((hud&&legacy_hud)?32:0)},corrected,false,
                   corrected?e:nullptr,corrected && !dx->resident_guide?g:nullptr,
                   false,nullptr,corrected?++grid_version:0);
        count_matched(corrected,slot!=nullptr);
    }

    // Per-slot explicit Matched Sync ticket API (supports --sync-overlap multi-slot
    // pipelining without relying on single global dx->pending or matched_source).
    struct MatchedTicket {
        int slot = -1;
        uint64_t source_id = 0;
        uint64_t proxy_fence = 0;
        double stamp = 0.0;
        double lead = -1.0;
        bool packed = false;
    };

    bool capture_matched_slot(ID3D11Texture2D* input, uint64_t id, double stamp, double capture_lead,
                              Dx12Hybrid::Lease* lease, UINT in_use_mask, MatchedTicket& out) {
        out = {};
        if (vk) {
            if (!id) throw std::runtime_error("Matched capture needs source id");
            vk->inputWhite = white;
            const int slot_idx = vk->capture_masked(input, cx, cy, nullptr, {}, in_use_mask);
            if (slot_idx < 0) {
                ++stats.vk_busy;
                return false;
            }
            vk_slot = slot_idx;
            ring[slot_idx].stamp = 0;
            ring[slot_idx].motion_stamp = 0.0;
            out.slot = slot_idx;
            out.source_id = id;
            const uint64_t pt = vk->slot_proxy_ticket(slot_idx);
            out.proxy_fence = pt ? pt : uint64_t(slot_idx + 1);
            out.stamp = stamp;
            out.lead = capture_lead;
            out.packed = false;
            sampled_at = stamp;
            dx_lead = capture_lead;
            if (!vk->direct) ++stats.copies;
            return true;
        }
        if (!dx || !dx->split_proxy || !id) throw std::runtime_error("Matched capture needs split DX12 proxy");
        if (!dx->begin(input, cx, cy, lease, 0, 0, in_use_mask)) {
            ++stats.dx12_pressure;
            return false;
        }
        const int slot_idx = dx->pending;
        ring[slot_idx].stamp = 0;
        ring[slot_idx].motion_stamp = 0.0;
        dx->render(nullptr, Settings{width, height, width, height, 0, is_hdr() ? 1 : 0, is_hdr() ? white : 1.f, 1},
                   Alignment{}, false, false, nullptr, nullptr, true, nullptr, 0, 0, 0, nullptr, slot_idx);
        out.slot = slot_idx;
        out.source_id = id;
        out.proxy_fence = dx->ring[slot_idx].proxy;
        out.stamp = stamp;
        out.lead = capture_lead;
        out.packed = false;
        sampled_at = stamp;
        dx_lead = capture_lead;
        if (dx->interop) ++stats.direct_inputs;
        else {
            ++stats.copies;
            stats.dx12_bytes += uint64_t(width) * height * (is_hdr() ? 8u : 4u);
        }
        return true;
    }

    const Dx12Hybrid::Slot& prepare_matched_slot(const MatchedTicket& tk, const Dx12Hybrid::Lease& lease) {
        if (!dx || !dx->split_proxy || tk.slot < 0 || tk.slot >= int(dx->slots) || !tk.source_id ||
            (dx->interop && (lease.owner != dx || lease.slot != &dx->ring[tk.slot])))
            throw std::runtime_error("No matched input");
        auto& slot = dx->ring[tk.slot];
        if (!slot.proxy || slot.proxy != tk.proxy_fence)
            throw std::runtime_error("Wrong matched proxy slot");
        if (!dx->motion_ready(slot)) {
            if (!wake) wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (!wake || !ResetEvent(wake) ||
                FAILED(dx->proxy_fence(UINT(tk.slot))->SetEventOnCompletion(slot.proxy, wake)) ||
                WaitForSingleObject(wake, 500) != WAIT_OBJECT_0 || !dx->motion_ready(slot))
                throw std::runtime_error("Matched proxy fence timed out");
        }
        return slot;
    }

    void finish_matched_slot(const MatchedTicket& tk, const Dx12Hybrid::Slot& slot) {
        matched_fence = slot.proxy;
        matched_source = tk.source_id;
        last = tk.stamp;
        ++stats.mapped;
    }

    static void unpack_matched_rows(const void* data, size_t pitch, int w, int y0, int y1, float* dest) {
        for (int y = y0; y < y1; ++y) {
            const auto* p = reinterpret_cast<const __fp16*>(static_cast<const BYTE*>(data) + size_t(y) * pitch);
            float* q = dest + size_t(y) * size_t(w) * 3;
            int x = 0;
            for (; x + 8 <= w; x += 8) {
                const auto v = vld4q_f16(p + 4 * x);
                for (int half = 0; half < 2; ++half) {
                    float32x4x3_t rgb;
                    for (int k = 0; k < 3; ++k)
                        rgb.val[k] = vcvt_f32_f16(half ? vget_high_f16(v.val[k]) : vget_low_f16(v.val[k]));
                    vst3q_f32(q + 3 * x + half * 12, rgb);
                }
            }
            for (; x < w; ++x) {
                const __fp16* sp = p + 4 * x;
                q[3 * x + 0] = float(sp[0]);
                q[3 * x + 1] = float(sp[1]);
                q[3 * x + 2] = float(sp[2]);
            }
        }
    }

    void await_matched_slot(const MatchedTicket& tk, const Dx12Hybrid::Lease& lease,
                            std::vector<float>& low_out, std::vector<float>& high_out) {
        if (vk) {
            const uint64_t pt = vk->slot_proxy_ticket(tk.slot);
            if (pt && pt != tk.proxy_fence)
                throw std::runtime_error("Wrong Vulkan matched proxy slot");
            void* mapped = vk->await_proxy(tk.slot, 500);
            if (!mapped) throw std::runtime_error("Vulkan matched proxy timed out");
            const size_t pitch = size_t(compact_w) * 8u;
            if (has_first()) {
                low_out.resize(size_t(grid1_w) * grid1_h * 3);
                unpack_matched_rows(mapped, pitch, grid1_w, 0, grid1_h, low_out.data());
            }
            auto& output = has_first() ? high_out : low_out;
            output.resize(size_t(grid2_w) * grid2_h * 3);
            unpack_matched_rows(static_cast<const BYTE*>(mapped) + size_t(grid1_h) * pitch,
                                pitch, grid2_w, 0, grid2_h, output.data());
            matched_fence = tk.proxy_fence;
            matched_source = tk.source_id;
            last = tk.stamp;
            ++stats.mapped;
            return;
        }
        const auto& slot = prepare_matched_slot(tk, lease);
        if (has_first()) {
            low_out.resize(size_t(grid1_w) * grid1_h * 3);
            unpack_matched_rows(slot.mapped, dx->compact_pitch, grid1_w, 0, grid1_h, low_out.data());
        }
        auto& output = has_first() ? high_out : low_out;
        output.resize(size_t(grid2_w) * grid2_h * 3);
        unpack_matched_rows(static_cast<const BYTE*>(slot.mapped) + size_t(grid1_h) * dx->compact_pitch,
                            dx->compact_pitch, grid2_w, 0, grid2_h, output.data());
        finish_matched_slot(tk, slot);
    }

    template <class Pool>
    void await_matched_slot(const MatchedTicket& tk, const Dx12Hybrid::Lease& lease,
                            std::vector<float>& low_out, std::vector<float>& high_out, Pool* pool) {
        const size_t total_pixels = (has_first() ? size_t(grid1_w) * size_t(grid1_h) : 0) +
                                    size_t(grid2_w) * size_t(grid2_h);
        if (!pool || pool->size() <= 1 || total_pixels < 220000) {
            await_matched_slot(tk, lease, low_out, high_out);
            return;
        }
        if (vk) {
            const uint64_t pt = vk->slot_proxy_ticket(tk.slot);
            if (pt && pt != tk.proxy_fence)
                throw std::runtime_error("Wrong Vulkan matched proxy slot");
            void* mapped = vk->await_proxy(tk.slot, 500);
            if (!mapped) throw std::runtime_error("Vulkan matched proxy timed out");
            const size_t pitch = size_t(compact_w) * 8u;
            const bool first_grid = has_first();
            if (first_grid) low_out.resize(size_t(grid1_w) * grid1_h * 3);
            auto& output = first_grid ? high_out : low_out;
            output.resize(size_t(grid2_w) * grid2_h * 3);
            const BYTE* base2 = static_cast<const BYTE*>(mapped) + size_t(grid1_h) * pitch;
            const int total_h = (first_grid ? grid1_h : 0) + grid2_h;
            pool->parallel_for([&](int band, int bands) {
                const int gy0 = (total_h * band) / bands;
                const int gy1 = (total_h * (band + 1)) / bands;
                if (first_grid) {
                    const int lo0 = gy0;
                    const int lo1 = std::min(gy1, grid1_h);
                    if (lo0 < lo1) unpack_matched_rows(mapped, pitch, grid1_w, lo0, lo1, low_out.data());
                    const int hi0 = std::max(0, gy0 - grid1_h);
                    const int hi1 = gy1 - grid1_h;
                    if (hi0 < hi1) unpack_matched_rows(base2, pitch, grid2_w, hi0, hi1, high_out.data());
                } else {
                    unpack_matched_rows(base2, pitch, grid2_w, gy0, gy1, output.data());
                }
            });
            matched_fence = tk.proxy_fence;
            matched_source = tk.source_id;
            last = tk.stamp;
            ++stats.mapped;
            return;
        }
        const auto& slot = prepare_matched_slot(tk, lease);
        const bool first_grid = has_first();
        if (first_grid) low_out.resize(size_t(grid1_w) * grid1_h * 3);
        auto& output = first_grid ? high_out : low_out;
        output.resize(size_t(grid2_w) * grid2_h * 3);
        const BYTE* base2 = static_cast<const BYTE*>(slot.mapped) + size_t(grid1_h) * dx->compact_pitch;
        const int total_h = (first_grid ? grid1_h : 0) + grid2_h;
        pool->parallel_for([&](int band, int bands) {
            const int gy0 = (total_h * band) / bands;
            const int gy1 = (total_h * (band + 1)) / bands;
            if (first_grid) {
                const int lo0 = gy0;
                const int lo1 = std::min(gy1, grid1_h);
                if (lo0 < lo1) unpack_matched_rows(slot.mapped, dx->compact_pitch, grid1_w, lo0, lo1, low_out.data());
                const int hi0 = std::max(0, gy0 - grid1_h);
                const int hi1 = gy1 - grid1_h;
                if (hi0 < hi1) unpack_matched_rows(base2, dx->compact_pitch, grid2_w, hi0, hi1, high_out.data());
            } else {
                unpack_matched_rows(base2, dx->compact_pitch, grid2_w, gy0, gy1, output.data());
            }
        });
        finish_matched_slot(tk, slot);
    }

    __fp16* matched_slot_fp16_write_ptr(const MatchedTicket& tk, bool upload) {
        if (vk) {
            if (tk.slot < 0 || tk.slot >= 3 || !tk.source_id) return nullptr;
            const size_t need = size_t(grid2_w) * size_t(grid2_h) * 4u;
            if (edit.data.size() != need) edit.data.resize(need);
            return edit.data.data();
        }
        if (!upload || !dx || !dx->resident_guide || dx->grid_ring ||
            dx->grid_pitch != UINT(grid2_w) * 8u ||
            tk.slot < 0 || tk.slot >= int(dx->slots) || !tk.source_id ||
            dx->ring[tk.slot].proxy != tk.proxy_fence || !dx->ring[tk.slot].write)
            return nullptr;
        return reinterpret_cast<__fp16*>(dx->ring[tk.slot].write);
    }

    void commit_matched_slot_packed(MatchedTicket& tk) {
        if (vk) {
            if (tk.slot < 0 || tk.slot >= 3 || !tk.source_id)
                throw std::runtime_error("Missing Vulkan matched upload slot");
            tk.packed = true;
            packed_upload = false;
            packed_source = tk.source_id;
            return;
        }
        if (!dx || tk.slot < 0 || tk.slot >= int(dx->slots) || !tk.source_id ||
            dx->ring[tk.slot].proxy != tk.proxy_fence || !dx->ring[tk.slot].write)
            throw std::runtime_error("Missing matched upload slot");
        tk.packed = true;
        packed_upload = true;
        packed_source = tk.source_id;
    }

    void pack_matched_slot(MatchedTicket& tk, const std::vector<float>& rgb, const std::vector<float>& proxy_rgb,
                           bool upload, overlay_extras::ImageTuning image = {}) {
        const size_t cells = size_t(grid2_w) * grid2_h;
        if (vk) {
            if (rgb.size() != cells * 3 || proxy_rgb.size() != cells * 3 || tk.slot < 0 || tk.slot >= 3 || !tk.source_id)
                throw std::runtime_error("Wrong Vulkan matched correction size");
            if (edit.data.size() != 4 * cells) edit.data.resize(4 * cells);
            auto* e = edit.data.data();
            const bool tuned = image.active();
            if (tuned) {
                tune_scratch.resize(size_t(grid2_w) * 4u + 32u);
                for (int y = 0; y < grid2_h; ++y) {
                    const float* g_row = proxy_rgb.data() + size_t(y) * size_t(grid2_w) * 3u;
                    universal_teacher::UniversalTeacherEngine::tune_edit_row(
                        rgb.data(), g_row, nullptr, grid2_w, grid2_h, y, image, tune_scratch.data());
                    const float* e_row = tune_scratch.data();
                    __fp16* dst_row = e + size_t(y) * size_t(grid2_w) * 4u;
                    for (int x = 0; x < grid2_w; x += 4) {
                        const auto v = vld3q_f32(e_row + 3 * x);
                        float16x4x4_t out{};
                        for (int c = 0; c < 3; c++) out.val[c] = vcvt_f16_f32(v.val[c]);
                        vst4_f16(dst_row + 4 * x, out);
                    }
                }
            } else {
                for (size_t i = 0; i < cells; i += 4) {
                    const auto v = vld3q_f32(rgb.data() + 3 * i);
                    float16x4x4_t out{};
                    for (int c = 0; c < 3; c++) out.val[c] = vcvt_f16_f32(v.val[c]);
                    vst4_f16(e + 4 * i, out);
                }
            }
            tk.packed = true;
            packed_upload = false;
            packed_source = tk.source_id;
            return;
        }
        if (rgb.size() != cells * 3 || proxy_rgb.size() != cells * 3 ||
            ((!dx || !dx->resident_guide) && (edit.data.size() != 4 * cells || guide.data.size() != 4 * cells)))
            throw std::runtime_error("Wrong matched correction size");
        if (!dx || tk.slot < 0 || tk.slot >= int(dx->slots) || !tk.source_id ||
            dx->ring[tk.slot].proxy != tk.proxy_fence)
            throw std::runtime_error("Missing matched upload slot");
        BYTE* dst = dx->ring[tk.slot].write;
        const bool slot_upload = upload && dst && !dx->grid_ring && dx->grid_pitch == UINT(grid2_w) * 8u;
        auto* e = slot_upload ? reinterpret_cast<__fp16*>(dst) : edit.data.data();
        const bool tuned = image.active();
        if (tuned) tune_scratch.resize(size_t(grid2_w) * 4u + 32u);
        if (dx->resident_guide) {
            if (!slot_upload) throw std::runtime_error("Missing matched edit upload");
            if (tuned) {
                for (int y = 0; y < grid2_h; ++y) {
                    const float* g_row = proxy_rgb.data() + size_t(y) * size_t(grid2_w) * 3u;
                    universal_teacher::UniversalTeacherEngine::tune_edit_row(
                        rgb.data(), g_row, nullptr, grid2_w, grid2_h, y, image, tune_scratch.data());
                    const float* e_row = tune_scratch.data();
                    __fp16* dst_row = e + size_t(y) * size_t(grid2_w) * 4u;
                    for (int x = 0; x < grid2_w; x += 4) {
                        const auto v = vld3q_f32(e_row + 3 * x);
                        float16x4x4_t out{};
                        for (int c = 0; c < 3; c++) out.val[c] = vcvt_f16_f32(v.val[c]);
                        vst4_f16(dst_row + 4 * x, out);
                    }
                }
            } else {
                for (size_t i = 0; i < cells; i += 4) {
                    const auto v = vld3q_f32(rgb.data() + 3 * i);
                    float16x4x4_t out{};
                    for (int c = 0; c < 3; c++) out.val[c] = vcvt_f16_f32(v.val[c]);
                    vst4_f16(e + 4 * i, out);
                }
            }
        } else {
            auto* g = slot_upload ? reinterpret_cast<__fp16*>(dst + dx->grid_bytes) : guide.data.data();
            if (tuned) {
                for (int y = 0; y < grid2_h; ++y) {
                    const float* g_row = proxy_rgb.data() + size_t(y) * size_t(grid2_w) * 3u;
                    universal_teacher::UniversalTeacherEngine::tune_edit_row(
                        rgb.data(), g_row, nullptr, grid2_w, grid2_h, y, image, tune_scratch.data());
                    const float* e_row = tune_scratch.data();
                    for (int x = 0; x < grid2_w; x += 4) {
                        const size_t pos = size_t(y) * size_t(grid2_w) + size_t(x);
                        pack_four(e_row + 3 * x, g_row + 3 * x, vdup_n_f16(1.f), e + 4 * pos, g + 4 * pos);
                    }
                }
            } else {
                for (size_t i = 0; i < cells; i += 4)
                    pack_four(rgb.data() + 3 * i, proxy_rgb.data() + 3 * i, vdup_n_f16(1.f), e + 4 * i, g + 4 * i);
            }
        }
        tk.packed = slot_upload;
        packed_upload = slot_upload;
        packed_source = tk.source_id;
    }

    void draw_matched_slot(IDXGISwapChain1* chain, const MatchedTicket& tk, float scale, bool hud,
                           bool corrected, ID3D12Resource* offscreen_rt = nullptr,
                           int lock_mode = 0, bool continuous = false,
                           int split_x = 0, int split_mode = 0, int xray_mode = 0) {
        if (vk) {
            const uint64_t pt = vk->slot_proxy_ticket(tk.slot);
            if (pt && pt != tk.proxy_fence)
                throw std::runtime_error("Wrong Vulkan matched proxy slot");
            if (tk.slot < 0 || tk.slot >= 3 || !tk.source_id || (corrected && !tk.packed))
                throw std::runtime_error("Stale Vulkan matched correction");
            const int xray_bits = (std::clamp(xray_mode, 0, 2) & 3) << 6;
            const int reg = (hud ? 2 : 0) | (continuous ? 8 : 0) | ((hud && legacy_hud) ? 32 : 0) | xray_bits | 256;
            AsyncVk::Frame f{width, height, width, height, corrected ? 7 : 0, is_hdr() ? 1 : 0, is_hdr() ? white : 1.f, 1,
                             0.0f, 0.0f, scale, 1.0f, 0, 0, lock_mode, reg,
                             grid1_w, grid1_h, grid2_w, grid2_h, split_x, split_mode, {0, 0}};
            vk->render_slot(tk.slot, f, nullptr, corrected ? edit.data.data() : nullptr, corrected ? ++grid_version : 0);
            if (!corrected) ++stats.unedited;
            ++stats.resident_draws;
            matched_source = packed_source = 0;
            ++stats.submitted;
            ++stats.frames;
            ++stats.vk_frames;
            return;
        }
        if (!dx || tk.slot < 0 || tk.slot >= int(dx->slots) || !tk.source_id ||
            dx->ring[tk.slot].proxy != tk.proxy_fence || (corrected && dx->resident_guide && !tk.packed))
            throw std::runtime_error("Stale matched correction");
        const BYTE* slot_ptr = (corrected && tk.packed) ? dx->ring[tk.slot].write : nullptr;
        const void* e = slot_ptr ? slot_ptr : static_cast<const void*>(edit.data.data());
        const void* g = (slot_ptr && !dx->resident_guide) ? (slot_ptr + dx->grid_bytes) : static_cast<const void*>(guide.data.data());
        const int xray_bits = (std::clamp(xray_mode, 0, 2) & 3) << 6;
        const int reg = (hud ? 2 : 0) | (continuous ? 8 : 0) | ((hud && legacy_hud) ? 32 : 0) | xray_bits;
        dx->render(chain, Settings{width, height, width, height, 0, is_hdr() ? 1 : 0, is_hdr() ? white : 1.f, 1},
                   Alignment{0, 0, scale, 1, 0, 0, lock_mode, reg}, corrected, false,
                   corrected ? e : nullptr, (corrected && !dx->resident_guide) ? g : nullptr,
                   false, nullptr, corrected ? ++grid_version : 0,
                   split_x, split_mode, nullptr, tk.slot, tk.proxy_fence, offscreen_rt);
        count_matched(corrected, slot_ptr != nullptr);
    }
    void count_matched(bool corrected,bool slot) {
        if(!corrected) ++stats.unedited;
        if(slot && dx->resident_guide) ++stats.resident_draws;
        if(slot) stats.direct_bytes+=(dx->resident_guide?1ull:2ull)*dx->grid_bytes;
        matched_source=packed_source=0;
        ++stats.submitted;
        ++stats.frames;
        ++stats.dx12_frames;
    }

    template<bool Guide=false>
    static void unpack(const void* data, size_t pitch, int w, int h, float* dest, bool& same,
                       Dx12Hybrid::Slip* slip=nullptr,int offset=0,Dx12Hybrid::Slip* mirror=nullptr) {
        for(int y=0;y<h;++y) {
            auto p=reinterpret_cast<const __fp16*>(static_cast<const BYTE*>(data)+y*pitch);
            auto q=dest+size_t(y)*w*3;
            auto block=[&](int x,uint8_t* alpha,uint8_t* other=nullptr) {
                auto v=vld4q_f16(p+4*x);
                if(alpha) {
                    auto bytes=vqmovn_u16(vcvtq_u16_f16(v.val[3]));
                    vst1_u8(alpha,bytes);
                    if(other) vst1_u8(other,bytes);
                }
                for (int half = 0; half < 2; ++half) {
                    float32x4x3_t rgb;
                    for (int k = 0; k < 3; ++k)
                        rgb.val[k] = vcvt_f32_f16(half ? vget_high_f16(v.val[k]) : vget_low_f16(v.val[k]));
                    auto dst = q + 3 * x + half * 12;
                    if (same) {
                        auto old = vld3q_f32(dst);
                        auto equal = vceqq_f32(old.val[0], rgb.val[0]);
                        for (int k = 1; k < 3; ++k)
                            equal = vandq_u32(equal, vceqq_f32(old.val[k], rgb.val[k]));
                        same = vminvq_u32(equal) != 0;
                    }
                    vst3q_f32(dst, rgb);
                }
            };
            int start=0;
            if constexpr(Guide) {
                if(y+offset<288) {
                    for(int tile=0;tile<5;++tile) {
                        auto* row=slip->guide_row(y+offset,tile);
                        auto* other=mirror?mirror->guide_row(y+offset,tile):nullptr;
                        for(int x=0;x<32;x+=8) block(tile*32+x,row+x,other?other+x:nullptr);
                    }
                    start=160;
                }
            }
            for(int x=start;x<w;x+=8) block(x,nullptr);
        }
    }
    const BYTE* prior_low() const {
        const auto& s=dx->ring[reference_slot];
        if(!reference_proxy || s.proxy!=reference_proxy || !s.mapped)
            throw std::runtime_error("Expired low-grid reference");
        return s.mapped;
    }
    bool exact_low(const std::vector<float>& data) const {
        return data.size()==low_oracle.size() &&
            std::memcmp(data.data(),low_oracle.data(),data.size()*sizeof(float))==0;
    }
    void restore_first() {
        bool compare=false;
        unpack(prior_low(),dx->compact_pitch,grid1_w,grid1_h,first.data(),compare);
        reference_slot=-1;
        if(check_low && !exact_low(first)) throw std::runtime_error("Restored low-grid mismatch");
        ++stats.low_restores;
    }
    // Capture thread only, under the worker mailbox mutex. The worker
    // receives an owned float vector, never a pointer to mapped GPU data.
    void offer_first(std::vector<float>& pending) {
        if(reference_slot>=0) restore_first();
        if(transfer_low && latest_slot>=0 && first.size()==pending.size() &&
           dx && dx->player_warp && (!transfer_on_hold || dx->bypass_warp) && dx->ring[latest_slot].proxy) {
            reference_slot=latest_slot;
            reference_proxy=dx->ring[latest_slot].proxy;
            first.swap(pending);
            ++stats.low_swaps;
        } else pending=first;
        if(check_low && !exact_low(pending)) throw std::runtime_error("Low-grid offer mismatch");
    }
    // Compare the same widened RGB lanes as unpack(), ignoring motion alpha
    // and the unused edge of the stacked input. Called only if grid 2 matched.
    static bool matches_low(const BYTE* src,size_t pitch,int w,int h,const float* rgb) {
        for(int y=0;y<h;++y) for(int x=0;x<w;x+=4) {
            auto v=vld4_f16(reinterpret_cast<const __fp16*>(src+y*pitch)+4*x);
            auto old=vld3q_f32(rgb+3*(y*w+x));
            auto eq=vceqq_f32(old.val[0],vcvt_f32_f16(v.val[0]));
            for(int k=1;k<3;++k)
                eq=vandq_u32(eq,vceqq_f32(old.val[k],vcvt_f32_f16(v.val[k])));
            if(!vminvq_u32(eq)) return false;
        }
        return true;
    }
    // One read of the mapped proxy. Preserve the exact packed comparison,
    // including the alpha lane, signed zero and first-pass row padding.
    static void unpackTracked(const void* data,int stride,int w,int h,float* dest,uint16_t* prior,bool& same) {
        const auto* src=static_cast<const __fp16*>(data);
        for(int y=0;y<h;++y) for(int x=0;x<stride;x+=8) {
            auto p=src+4*(y*stride+x);
            auto old=prior+4*(y*stride+x);
            auto v=vld4q_f16(p);
            if(same) {
                auto prev=vld4q_u16(old);
                auto eq=vdupq_n_u16(0xffff);
                for(int k=0;k<4;++k)
                    eq=vandq_u16(eq,vceqq_u16(prev.val[k],vreinterpretq_u16_f16(v.val[k])));
                same=vminvq_u16(eq)!=0;
            }
            if(!same) {
                uint16x8x4_t bits;
                for(int k=0;k<4;++k) bits.val[k]=vreinterpretq_u16_f16(v.val[k]);
                vst4q_u16(old,bits);
            }
            if(x>=w) continue;
            for(int half=0;half<2;++half) {
                float32x4x3_t rgb;
                for(int k=0;k<3;++k)
                    rgb.val[k]=vcvt_f32_f16(half?vget_high_f16(v.val[k]):vget_low_f16(v.val[k]));
                vst3q_f32(dest+(y*w+x)*3+half*12,rgb);
            }
        }
    }
    bool poll(universal_teacher::UniversalTeacherEngine& a, universal_teacher::UniversalTeacherEngine& b,
              returnal_fast::ThreadPool& pool, hexen::Rate rate=hexen::Rate::Full,double work=0) {
        return poll(&a, b, pool, rate, work);
    }
    bool poll(universal_teacher::UniversalTeacherEngine* a, universal_teacher::UniversalTeacherEngine& b,
              returnal_fast::ThreadPool& pool, hexen::Rate rate=hexen::Rate::Full,double work=0,
              Dx12Hybrid::Slot* scoring=nullptr) {
        Slot* found = nullptr;
        bool seed=false,observe=false;
        D3D11_MAPPED_SUBRESOURCE m{};
        if(vk) {
            last_ion_token={};
            struct ReadyVkSlot { int idx; double stamp; uint64_t seq; void* data; };
            ReadyVkSlot ready_vk[3]{};
            int ready_vk_n = 0;
            for(int i=0;i<3;++i) {
                auto& s=ring[i];
                if(!s.stamp) continue;
                if(auto data=vk->completed(i)) {
                    ready_vk[ready_vk_n++] = {i, s.stamp, s.capture_seq, data};
                    if(!found || s.stamp > found->stamp) {
                        found=&s;
                        m.pData=data;
                        m.RowPitch=compact_w*8;
                        last_ion_token=vk->completed_ion_token(i);
                    }
                }
            }
            if(!found) return false;
            vk_last_polled_seq = found->capture_seq;
            if (on_vk_step_frame && ready_vk_n > 0) {
                for (int a = 0; a < ready_vk_n; ++a)
                    for (int b = a + 1; b < ready_vk_n; ++b)
                        if (ready_vk[b].stamp < ready_vk[a].stamp)
                            std::swap(ready_vk[a], ready_vk[b]);
                const size_t pitch = size_t(compact_w) * 8u;
                for (int a = 0; a < ready_vk_n; ++a) {
                    const void* high_ptr = static_cast<const BYTE*>(ready_vk[a].data) + size_t(grid1_h) * pitch;
                    on_vk_step_frame(ready_vk[a].idx, high_ptr, pitch, grid2_w, grid2_h,
                                     ready_vk[a].seq, ready_vk[a].stamp);
                }
            }
        } else if(dx) {
            // A switch may leave different fences in flight. A larger value
            // on the other timeline never authorizes a readback.
            const auto direct=dx->selection || !dx->compute ? dx->retired() : 0;
            const auto asyncDone=dx->compute ? dx->proxy_done->GetCompletedValue() : 0;
            if (asyncDone==UINT64_MAX) throw std::runtime_error("DX12 proxy device removed");
            for(int i=0;i<3;++i) {
                const auto& s=dx->ring[i];
                if(ring[i].stamp && s.proxy<=(s.async_proxy?asyncDone:direct) && (!found || ring[i].stamp>found->stamp))
                    found=ring+i;
            }
            if(!found) return false;
            vk_last_polled_seq = found->capture_seq;
            if (dx->selection) {
                const auto& s=dx->ring[found-ring];
                dx->router.observe(s.generation,s.submitted,s.delta,
                                   Dx12QueueTrace::clock_ms()-s.submitted,*dx->selection);
            }
            // Shadow scores a retired proxy even when the real draw missed
            // its midpoint. No waits, extra slot ownership or presentation.
            observe=dx->camera_shadow && found->motion_stamp>0;
            if(observe) scoring=&dx->ring[found-ring];
            // Only use a proxy already picked up for neural inference. No
            // wake, extra readback, draw or wait during optional cooldown.
            auto& slot=dx->ring[found-ring];
            const bool prime=slot.prime_motion && dx->slip && (dx->slip->display.rejoining || slot.slow_prime);
            if(slot.warm_motion && dx->slip && (prime || dx->slip->budget.recovering()) &&
               found->motion_stamp>dx->slip->motion.stamp) {
                if(dx->player_warp && slot.slow_prime && dx->slip->fuse_alpha) {
                    // Defer until RGB unpack can provide the guide without a second read.
                    seed=!dx->bypass_warp && !dx->slip->budget.quiet &&
                         found->motion_stamp>=dx->slip->budget.previous_source;
                    if(seed) scoring=&slot;
                } else {
                    const double start=Dx12QueueTrace::clock_ms();
                    dx->read_motion(slot,found->motion_stamp);
                    stats.slip_warm_ms+=Dx12QueueTrace::clock_ms()-start;
                    ++stats.slip_warm;
                    stats.primed+=prime && !slot.slow_prime;
                    stats.slow_samples+=slot.slow_prime;
                }
            }
            m.pData=slot.mapped;
            m.RowPitch=dx->compact_pitch;
        } else {
        for (auto& slot : ring)
            if (slot.stamp) {
                auto hr = ctx->GetData(slot.event.Get(), nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH);
                hr_check(hr, "Hybrid slot query");
                if (hr == S_OK && (!found || slot.stamp > found->stamp))
                    found = &slot;
            }
        if (!found)
            return false;
        auto hr = ctx->Map(found->input.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING)
            return false;
        hr_check(hr, "Hybrid proxy map");
        }
        // The packed proxy is RGBA16F, the QNN frontend expects interleaved
        // RGB float values. The first and second grid pitches need not match.
        bool same = ready;
        float change=0;
        if (ready && rate!=hexen::Rate::Full) {
            // Read only from the mapped texture. Never write combined memory.
            int n=0;
            for (int y=4;y<grid2_h;y+=9) {
                auto src=(const __fp16*)((const BYTE*)m.pData+(grid1_h+y)*m.RowPitch);
                for(int x=4+y%5;x<grid2_w;x+=11) {
                    auto old=second.data()+3*(grid2_w*y+x);
                    float diff=0;
                    for(int k=0;k<3;++k) diff+=std::abs(old[k]-float(src[x*4+k]));
                    change+=std::min(.5f,diff);
                    ++n;
                }
            }
            change/=std::max(1,n);
        }
        const bool worker=vk && found->worker;
        bool ignore_low=false;
        bool& same_low=reference_slot>=0 ? ignore_low : same;
        auto high=static_cast<const BYTE*>(m.pData)+size_t(grid1_h)*m.RowPitch;
        auto* witness=dx && found->motion_stamp>0?dx->witness.get():nullptr;
        const bool fused=scoring && dx && dx->slip && dx->slip->fuse_alpha && dx->camera &&
            scoring==&dx->ring[found-ring] && scoring->proxy;
        if((fused || witness) && grid1_w>=160 && grid2_w>=160 && grid1_h>0 && grid1_h+grid2_h>=288) {
            auto* dest=fused?dx->slip.get():witness;
            auto* mirror=fused?witness:nullptr;
            unpack<true>(m.pData,m.RowPitch,grid1_w,grid1_h,first.data(),same_low,dest,0,mirror);
            unpack<true>(high,m.RowPitch,grid2_w,grid2_h,second.data(),same,dest,grid1_h,mirror);
            if(witness) {
                const auto& current=dx->ring[found-ring];
                auto& record=stats.opportunities.at(current.opportunity);
                if(record.observed!=-1) throw std::runtime_error("Duplicate opportunity pickup");
                auto pred=witness->field.advance(witness->motion,found->motion_stamp,
                    witness->field.perspective?&stats.observer_audit:nullptr);
                if(witness->field.perspective_mask) stats.lens_indices.push_back(current.opportunity);
                if(witness->field.depth_mask) {
                    LARGE_INTEGER done{};
                    QueryPerformanceCounter(&done);
                    stats.depth_tags.push_back({current.opportunity,done.QuadPart});
                }
                record.observed=pred.packed()?int(pred.support):0;
            }
            if(fused) dx->slip->unpacked_proxy=scoring->proxy;
            if(seed && fused) {
                const double start=Dx12QueueTrace::clock_ms();
                dx->read_motion(*scoring,found->motion_stamp);
                dx->slip->seed_left=2;
                stats.slip_warm_ms+=Dx12QueueTrace::clock_ms()-start;
                ++stats.slip_warm;
                ++stats.slow_samples;
            } else if(fused) ++stats.slip_fused_guides;
        } else {
            if(has_first() && (!worker || verify))
                unpack(m.pData,m.RowPitch,grid1_w,grid1_h,first.data(),same_low);
            unpack(high,m.RowPitch,grid2_w,grid2_h,second.data(),same);
        }
        if(observe)
            stats.slip_supported+=stats.measure_motion(*dx,*scoring,found->motion_stamp).packed()!=0;
        if(reference_slot>=0) {
            if(check_low && !matches_low(prior_low(),dx->compact_pitch,grid1_w,grid1_h,low_oracle.data()))
                throw std::runtime_error("Low-grid reference mismatch");
            if(same) {
                same=matches_low(prior_low(),dx->compact_pitch,grid1_w,grid1_h,first.data());
                if(check_low && same!=(low_oracle==first))
                    throw std::runtime_error("Low-grid duplicate decision mismatch");
                ++stats.low_compares;
            }
            reference_slot=-1;
        }
        if(transfer_low && dx) {
            latest_slot=int(found-ring);
            if(check_low) {
                if(ready && !low_oracle.empty()) {
                    bool equal=low_oracle==first;
                    // The full duplicate decision also depends on grid 2.
                    if(same && !equal) throw std::runtime_error("Missed low-grid change");
                    ++stats.low_checks;
                }
                low_oracle=first;
            }
        }
        // An ownership switch needs a complete input even on a static scene.
        if(worker_owned!=worker) same=false;
        worker_owned=worker;
        if(!dx && !vk) ctx->Unmap(found->input.Get(), 0);
        if (verify) {
            const double begin=Dx12QueueTrace::clock_ms();
            auto status = ctx->Map(found->control.Get(), 0, D3D11_MAP_READ, vk ? 0 : D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
            hr_check(status, "Hybrid control map");
            const double mapped=Dx12QueueTrace::clock_ms();
#ifdef HEXEN_VK_PRIME
            if(vk && vk->trial.fieldBox){
                if(has_first()) verifyBox(m,grid1_w,grid1_h,first);
                verifyBox(m,grid2_w,grid2_h,second);
            } else
#endif
            if (is_hdr()) {
                if (has_first() && a)
                    a->downsample_proxy_pair_rgba16f((const BYTE*)m.pData, m.RowPitch, check1, b, check2, 1.f / white, pool);
                else
                    b.downsample_proxy_rgba16f((const BYTE*)m.pData, m.RowPitch, check2, 1.f / white, pool);
            } else {
                if (has_first() && a)
                    a->downsample_proxy_pair((const BYTE*)m.pData, m.RowPitch, check1, b, check2, pool);
                else
                    b.downsample_proxy((const BYTE*)m.pData, m.RowPitch, check2, pool);
            }
            const double built=Dx12QueueTrace::clock_ms();
            ctx->Unmap(found->control.Get(), 0);
            stats.reference_ms.push_back({mapped-begin,built-mapped});
            const auto before=stats.mismatches;
            auto compare = [&](const auto& lhs, const auto& rhs) {
                if (lhs.size() != rhs.size())
                    throw std::runtime_error("Hybrid grid mismatch");
                for (size_t i = 0; i < lhs.size(); ++i) {
                    stats.mismatches += lhs[i] != rhs[i];
                    ++stats.samples;
                    stats.worst = std::max(stats.worst, std::abs(lhs[i] - rhs[i]));
                }
            };
            if(!vk || !vk->trial.fieldBox){
                if (has_first()) compare(first, check1);
                compare(second, check2);
            }
            if(vk && stats.mismatches!=before)
                std::fprintf(stderr,"[vk-check] frame=%llu slot=%d extent=%dx%d different=%llu\n",
                    (unsigned long long)stats.vk_frames,int(found-ring),width,height,
                    (unsigned long long)(stats.mismatches-before));
            ++stats.checked;
        }
        last = found->stamp;
        lead = found->lead;
        for (auto& slot : ring)
            if (slot.stamp && slot.stamp <= last)
                slot.stamp = 0;
        ready = true;
        ++stats.mapped;
        if (!same || rate!=cadence.mode) {
            if (!same) stable_since=last;
            offered=!cadence.take(last,change,rate,work);
            awaiting_settle=offered;
            if (cadence.reset_at==last) predictor.clear();
            if (offered) ++stats.deferred;
        } else {
            ++stats.duplicate;
            // With worker pickup no capture-thread offer sets this bit.
            // Let repeated frames reach the normal idle-power check.
            if(worker) offered=true;
            // A stopped camera may have landed on a skipped image. Offer it once.
            if (awaiting_settle && last-stable_since>=45) {
                cadence.urgent=true;
                offered=!cadence.take(last,0,rate,work);
                awaiting_settle=false;
                ++stats.settled;
            }
        }
        return true;
    }
    void passthrough(IDXGISwapChain1* chain, ID3D12Resource* borrowed) {
        if (!dx || !borrowed || dx->work==Dx12Hybrid::Work::Full)
            throw std::runtime_error("Missing direct passthrough source");
        dx->render(chain,Settings{width,height,width,height,0,is_hdr()?1:0,is_hdr()?white:1.f,1},Alignment{},
                   false,false,nullptr,nullptr,false,borrowed);
        if (dx->work==Dx12Hybrid::Work::Blit) ++stats.blits;
        else if (dx->work==Dx12Hybrid::Work::Draw) ++stats.plain_draws;
        else { ++stats.proxy_only; ++stats.submitted; }
        ++stats.unedited;
        ++stats.dx12_frames;
        ++stats.frames;
    }
    // Publish only after submission. A target change between finish and
    // Present must never make the preceding contents look like a new proxy.
    void vk_input_stamp(bool worker) {
        ring[vk_slot].worker=worker;
        ring[vk_slot].stamp=sampled_at;
        ring[vk_slot].lead=dx_lead;
        ring[vk_slot].capture_seq=++vk_capture_seq;
    }
    void vk_presented(bool worker) {
        if(last!=sampled_at) vk_input_stamp(worker);
        ++stats.submitted;
        ++stats.vk_frames;
        if (vk) {
            const auto fs = vk->flow_stats();
            stats.vk_direct.flowStillTiles = fs[0];
            stats.vk_direct.flowMovedTiles = fs[1];
            stats.vk_direct.flowGaveUpTiles = fs[2];
            stats.vk_direct.flowCatchupTiles = fs[3];
        }
        if(!compare_output) return;
        auto actual=static_cast<const __fp16*>(vk->checked_output());
        if(vk->trial.fieldBox){
            // Replay the same grid in the independent D3D11 reconstruction.
            // verifyBox tests its sample values separately against the CPU.
            if(!owned_view) throw std::runtime_error("Box verification needs a private source");
            source=owned_view; // finish() released the live view before Present.
            ctx->UpdateSubresource(compact.Get(),0,nullptr,vk->checked_box_grid(),compact_w*8,0);
            if(checkPose.regional&4) draw(flow_target,2,checkPose);
            draw(reference_target,checkAction,checkPose,checkSplit,checkX);
            source.Reset();
            ctx->CopyResource(reference_read.Get(),reference.Get());
        }
        D3D11_MAPPED_SUBRESOURCE m{};
        hr_check(ctx->Map(reference_read.Get(),0,D3D11_MAP_READ,0,&m),"Map reference");
        bool invalid=false;
        for(int y=0;y<height;y+=7) {
            auto expected=reinterpret_cast<const __fp16*>(static_cast<const BYTE*>(m.pData)+m.RowPitch*y);
            for(int x=(y/7)%11;x<width;x+=11) for(int c=0;c<4;++c) {
                float value=actual[(size_t(y)*width+x)*4+c];
                float error=std::abs(value-float(expected[4*x+c]));
                invalid|=!std::isfinite(error) || (c==3 && value!=1.f);
                stats.vk_worst=std::max(stats.vk_worst,error);
                stats.vk_differences+=error>.002f;
                ++stats.vk_channels;
            }
        }
        ctx->Unmap(reference_read.Get(),0);
        if(invalid) throw std::runtime_error("Invalid Vulkan output");
        ++stats.vk_checks;
    }
    template <class Match>
    void finish(ID3D11Texture2D* back, const universal_teacher::PublishedEffect* effect, Match& match,
                float strength, int lock, bool regions, bool hud, double now, double period,
                double work=0, bool local_motion=false, Target target={},IDXGISwapChain1* chain=nullptr,
                overlay_extras::ImageTuning image={}, int split_mode=0, int split_x=0, int xray_mode=0) {
        if (!dx && !vk && !target)
            hr_check(device->CreateRenderTargetView(back, nullptr, &target), "Hybrid output");
        const bool cont_mode = !verify && !compare_output;
        const bool cont_scene = cont_mode && effect &&
            second.size() == effect->proxy.size() &&
            second.size() == size_t(grid2_w) * size_t(grid2_h) * 3 &&
            hexen::is_continuous_scene(effect->proxy.data(), second.data(), grid2_w, grid2_h);
        float age_weight = 1.f;
        if (effect && effect->capture_ms >= cadence.cut_at) {
            age_weight = cont_mode
                ? hexen::continuous_async_age_weight(now - effect->capture_ms, now - last, period, work,
                    effect->capture_ms >= stable_since, regions && local_motion, cont_scene)
                : hexen::hybrid_age_weight(now - effect->capture_ms, now - last, period, work,
                    effect->capture_ms >= stable_since, regions && local_motion);
            if (age_weight <= 0) {
                match.accept = false;
                ++stats.stale;
            } else {
                if (age_weight < 1) ++stats.faded;
                if (!match.accept && cont_scene) {
                    // Continuous scene whose pan exceeded global shift search: keep
                    // smooth ambient lighting from the prior scene instead of blanking.
                    match.accept = true;
                    match.ambient_only = true;
                    match.weight = std::max(match.weight, 0.72f);
                }
            }
        } else {
            match.accept = false;
        }
        bool direct_dx12_pack = false;
        const int candidate=staged_pair;
        staged_pair=-1;
        // In continuous Async mode, let GPU refineMotion see all valid prior cells
        // (unit_alpha=true) and let the two-band shader preserve broad ambient lighting
        // instead of pre-blanking 8x8 parallax tiles before GPU motion refinement runs.
        const bool use_pre_mask = regions && !match.identity_match && !cont_mode;
        if (match.accept) {
            const int gw = grid2_w, gh = grid2_h;
            const bool use_af = gpu_antiflicker && !verify && !compare_output;
            bool af_changed = false;
            const float* raw_edit = generated ? generated->data() : effect->edit.data();
            const float* base_edit = raw_edit;
            if (use_af) {
                const uint64_t key_ver = effect->ready_seq ? effect->ready_seq
                                                           : (effect->source_seq ? effect->source_seq : uint64_t(effect->capture_ms * 1000.0));
                base_edit = edit_filter.update(key_ver, now, gw, gh, effect->proxy.data(), raw_edit,
                                               float(match.dx) + match.sub_dx, float(match.dy) + match.sub_dy,
                                               &af_changed);
            }
            auto row = [&](int y, bool colors) {
                auto p = colors ? effect->proxy.data() : base_edit;
                return match.motion ? match.motion->row(p, y, gw * 3, colors) : p + size_t(y) * gw * 3;
            };
            if (use_pre_mask) {
                if (!guard.build([&](int y) { return row(y, true); }, second.data(), gw, gh, match.dx,
                                 match.dy)) {
                    match.accept = false;
                    ++stats.blocked;
                }
                stats.masked += guard.cleared;
            }
            if (match.accept && (af_changed || (use_pre_mask && last_mask_stamp != stable_since) || match.motion || was_local ||
                                 uploaded_prediction!=predicted_at || uploaded != effect->capture_ms ||
                                 !(uploaded_image == image))) {
                const bool tuned = image.active();
                if (tuned) tune_scratch.resize(size_t(gw) * 4 + 32);
                if (!++grid_version) ++grid_version;
                auto* packed_edit=edit.data.data();
                auto* packed_guide=guide.data.data();
                const bool staged=!use_af && candidate>=0 && dx && !generated && !match.motion && !tuned &&
                    (!use_pre_mask || !guard.cleared) &&
                    staged_seq==effect->source_seq && staged_capture==effect->capture_ms &&
                    staged_effect.lock().get()==effect && dx->pairs[candidate].direct_packed &&
                    dx->pairs[candidate].version==0;
                if(staged) {
                    dx->active_pair=candidate;
                    dx->pairs[candidate].version=grid_version;
                    direct_dx12_pack=true;
                    stats.direct_bytes+=uint64_t(gw)*gh*16;
                    ++stats.pack_hits;
                } else if(vk && direct_pack) {
                    auto dst=vk->pack_target(grid_version,{packed_guide,packed_edit});
                    packed_edit=static_cast<__fp16*>(dst.edit);
                    packed_guide=static_cast<__fp16*>(dst.guide);
                    stats.direct_bytes+=uint64_t(gw)*gh*16;
                } else if (dx && dx->grid_ring && !dx->host_grid && dx->grid_pitch == UINT(gw * 8)) {
                    if (BYTE* dst = dx->pack_target(grid_version)) {
                        packed_edit = reinterpret_cast<__fp16*>(dst);
                        packed_guide = reinterpret_cast<__fp16*>(dst + dx->grid_bytes);
                        direct_dx12_pack = true;
                        stats.direct_bytes += uint64_t(gw) * gh * 16;
                    }
                }
                const bool unit_alpha = !use_pre_mask;
                if(!staged) for (int y = 0; y < gh; ++y) {
                    const float* g = row(y, true);
                    const float* e = nullptr;
                    if (tuned) {
                        universal_teacher::UniversalTeacherEngine::tune_edit_row(
                            base_edit, g, match.motion, gw, gh, y, image, tune_scratch.data());
                        e = tune_scratch.data();
                    } else {
                        e = row(y, false);
                    }
                    for (int x = 0; x < gw; x += 4) {
                        int pos = y * gw + x;
                        pack_four(e+3*x,g+3*x,unit_alpha ? vdup_n_f16(1.f) : guard.alpha(pos),
                                  packed_edit+4*pos,packed_guide+4*pos);
                    }
                }
                if(!dx && (!vk || verify)) ctx->UpdateSubresource(edit.texture.Get(), 0, nullptr, packed_edit, gw * 8, 0);
                if(!dx && (!vk || verify)) ctx->UpdateSubresource(guide.texture.Get(), 0, nullptr, packed_guide, gw * 8, 0);
                uploaded_prediction=predicted_at;
                uploaded = effect->capture_ms;
                uploaded_image = image;
                was_local = match.motion != nullptr;
                last_mask_stamp = stable_since;
            }
        }
        if (!match.accept) {
            if (gpu_antiflicker) edit_filter.reset();
            ++stats.unedited;
            if (effect && cadence.mode!=hexen::Rate::Full) cadence.urgent=true;
        } else if (generated) ++stats.predicted;
        else if (effect->capture_ms<stable_since) ++stats.reused;
        bool cropped = source.Get() == owned_view.Get();
        const int cont_flags = cont_mode ? (8 + (match.ambient_only ? 16 : 0)) : 0;
        const int leg_hud_flag = (hud && legacy_hud) ? 32 : 0;
        const int xray_bits = (std::clamp(xray_mode, 0, 2) & 3) << 6;
        Alignment pose{float(match.dx)+match.sub_dx,float(match.dy)+match.sub_dy,strength*match.weight,
                       age_weight,cropped?0:cx,cropped?0:cy,lock,int(regions)+2*int(hud)+cont_flags+leg_hud_flag+xray_bits};
        const bool refine=match.accept && !match.ambient_only && regions && local_motion && sampled_at>last;
        if(refine) ++stats.refinements;
        if(vk) {
            const uint64_t cur_vk_seq = vk_capture_seq + 1u;
            // r40 Step 2: pass the true uncapped step count needed so the renderer knows when
            // the chain (>4 frames old or short history after reset) is incomplete.
            const int catchup_steps = (refine && vk->flow_catchup_available() && cur_vk_seq > vk_last_polled_seq)
                ? int(std::min<uint64_t>(1000u, cur_vk_seq - vk_last_polled_seq)) : 0;
            AsyncVk::Frame f{width,height,width,height,match.accept?7:0,is_hdr()?1:0,is_hdr()?white:1.f,1,
                pose.dx,pose.dy,pose.gain,pose.age,0,0,lock,pose.regional|(refine?4:0),
                grid1_w,grid1_h,grid2_w,grid2_h,split_x,split_mode,{0,catchup_steps}};
            if(compare_output && vk->trial.fieldBox){
                checkPose=pose;
                if(refine) checkPose.regional|=4;
                checkAction=f.action;
                checkSplit=split_mode;
                checkX=split_x;
                f.pad[0]=1;
            } else if(compare_output) {
                if(refine) { draw(flow_target,2,pose); pose.regional|=4; }
                draw(reference_target,match.accept?7:0,pose,split_mode,split_x);
                ctx->CopyResource(reference_read.Get(),reference.Get());
                f.pad[0]=1;
            }
            vk->render(f,guide.data.data(),edit.data.data(),grid_version);
        } else if(dx) {
            int slot=dx->pending;
            const uint64_t cur_dx_seq = vk_capture_seq + 1u;
            // r40 Step 2: pass the true uncapped step count needed so DX12 suppresses guided mode
            // when the chain (>4 frames old or short history after reset) is incomplete.
            const int catchup_steps = (refine && dx->inline_gpu_flow_step && cur_dx_seq > vk_last_polled_seq)
                ? int(std::min<uint64_t>(1000u, cur_dx_seq - vk_last_polled_seq)) : 0;
            dx->render(chain,Settings{width,height,width,height,0,is_hdr()?1:0,is_hdr()?white:1.f,1},
                       pose,match.accept,refine,
                       direct_dx12_pack?nullptr:edit.data.data(),
                       direct_dx12_pack?nullptr:guide.data.data(),
                       false,nullptr,grid_version,split_x,split_mode,
                       nullptr,-1,0,nullptr,catchup_steps);
            stats.skipped_proxy_bytes = dx->skipped_proxy_bytes;
            stats.dx12_grid_uploads = dx->grid_uploads;
            stats.dx12_grid_reuses = dx->grid_reuses;
            stats.dx12_host_grid_writes = dx->host_grid_writes;
            stats.dx12_inline_step_draws = dx->inline_step_draws;
            // Event is a hint only. poll() rechecks the completed fence.
            if(wake && wake_queue && FAILED(dx->proxy_fence(slot)->SetEventOnCompletion(dx->ring[slot].proxy,wake)))
                wake_queue.Reset();
            ring[slot].stamp=sampled_at;
            ring[slot].lead=dx_lead;
            ring[slot].capture_seq=++vk_capture_seq;
            ++stats.submitted;
            ++stats.dx12_frames;
        } else {
            if(refine){draw(flow_target,2,pose);pose.regional|=4;}
            draw(target,match.accept ? 7 : 0,pose,split_mode,split_x);
        }
        generated=nullptr;
        predicted_at=0;
        source.Reset();
        ++stats.frames;
    }
};
