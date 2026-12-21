#pragma once

#include "foveated_nr.hpp"
#include "third_party/json.hpp"
#include <filesystem>
#include <fstream>
#include <string>
#include <tuple>

namespace pipeline {
// A calibration may choose a grid and its sampling map, never a different
// model, pass family, power source, motion policy or execution mode.
struct Conditions {
    int ac, threads, deadline;
    double cap, boost;
    bool sync, two, native, motion, reproject;

    auto fields() const {
        return std::tie(ac,threads,deadline,cap,boost,sync,two,native,motion,reproject);
    }
};

struct Choice {
    int preset;
    foveated::Settings focus;
    double age;
};

class Governor {
    struct Entry {
        Conditions when;
        Choice choice;
    };
    std::vector<Entry> table;
    std::vector<Choice> ladder;
    Conditions previous{};
    size_t current=0;
    bool exhausted=false;
    double max_age=0, max_reject=0, last=0, start=0;
    int samples=0, late=0, rejected=0, bad=0, good=0;
    std::string objective_ = "balanced";
    std::string tradeoff_;
    std::string rail_;
    std::string fallback_reason_ = "unloaded";

    void clear_window() {
        start=0;
        samples=late=rejected=0;
    }
public:
    void reset() {
        ladder.clear();
        previous={};
        current=0;
        exhausted=false;
        bad=good=0;
        fallback_reason_ = table.empty() ? "unloaded" : "manual";
        clear_window();
    }
    bool loaded() const { return !table.empty(); }
    const std::string& objective() const { return objective_; }
    const std::string& tradeoff() const { return tradeoff_; }
    const std::string& rail() const { return rail_; }
    const std::string& fallback_reason() const { return fallback_reason_; }
    size_t active_tier() const { return current; }
    size_t tier_count() const { return ladder.size(); }

    template<class Presets>
    bool load(const std::filesystem::path& file,const std::string& key,const Presets& presets) {
        reset();
        table.clear();
        objective_ = "balanced";
        tradeoff_.clear();
        rail_.clear();
        fallback_reason_ = "unloaded";
        try {
            std::error_code ec;
            if (key.empty() || std::filesystem::file_size(file,ec)>262144 || ec) return false;
            std::ifstream stream(file);
            const auto doc=nlohmann::json::parse(stream);
            if (doc.at("version")!=1 || doc.at("key")!=key) return false;
            if (doc.contains("objective") && doc["objective"].is_string()) {
                const auto obj = doc["objective"].get<std::string>();
                if (obj=="performance" || obj=="balanced" || obj=="efficiency") objective_ = obj;
            }
            if (doc.contains("tradeoff")) {
                if (doc["tradeoff"].is_string()) {
                    tradeoff_ = doc["tradeoff"].get<std::string>();
                } else if (doc["tradeoff"].is_object()) {
                    tradeoff_ = doc["tradeoff"].dump();
                }
            }
            if (doc.contains("rail") && doc["rail"].is_string())
                rail_ = doc["rail"].get<std::string>();
            const auto& rows=doc.at("rows");
            if (!rows.is_array() || rows.size()>256) return false;
            const int ac=doc.at("ac").get<int>();
            max_age=doc.at("max_age").get<double>();
            max_reject=doc.at("max_reject").get<double>();
            if ((ac!=0 && ac!=1) || !(max_age>0 && max_age<=500 && max_reject>=0 && max_reject<=1)) return false;
            std::vector<Entry> valid;
            for (const auto& r:rows) {
                int idx=0;
                for (const auto& p:presets) {
                    if (r.at("preset")==p.id) break;
                    ++idx;
                }
                if (idx==int(presets.size()) || presets[idx].is_tile_ref) return false;
                const bool two=presets[idx].is_2x;
                const bool sync=r.at("mode")=="sync";
                if (!sync && r.at("mode")!="async") return false;
                Conditions c{ac,r.at("threads").get<int>(),r.at("deadline").get<int>(),
                             r.at("cap").get<double>(),doc.at("boost").get<float>(),sync,two,
                             doc.at("native").get<bool>(),r.at("motion").get<bool>(),doc.at("reproject").get<bool>()};
                const int center=r.at("center").get<int>();
                const double age=r.at("age").get<double>();
                if (center<20 || center>75 || age<=0 || age>max_age) return false;
                foveated::Settings f;
                const auto& policy=r.at("pair");
                if (policy!="off") {
                    f.enabled=true;
                    f.width=f.height=uint8_t(center);
                    if (two) {
                        for (unsigned i=1;i<std::size(foveated::policies);++i)
                            if (policy==foveated::policies[i]) f.pair=foveated::Pair(i);
                        if (f.pair==foveated::Pair::Off || (!sync && !foveated::first_only(f.pair)) ||
                            (f.pair==foveated::Pair::Dense && center>65)) return false;
                    } else if (!sync || policy!="single") return false;
                }
                valid.push_back({c,{idx,f,age}});
            }
            table.swap(valid);
            fallback_reason_ = table.empty() ? "unloaded" : "none";
        } catch (const std::exception&) {
            objective_ = "balanced";
            tradeoff_.clear();
            rail_.clear();
            fallback_reason_ = "unloaded";
            return false;
        }
        return loaded();
    }

    const Choice* choose(Conditions state) {
        if (state.fields()!=previous.fields()) {
            reset();
            previous=state;
            // Rows arrive in score order. Keep only meaningful latency savings.
            for (const auto& e:table)
                if (e.when.fields()==state.fields() &&
                    (ladder.empty() || e.choice.age<ladder.back().age*.92))
                    ladder.push_back(e.choice);
            if (!table.empty())
                fallback_reason_ = ladder.empty() ? "conditions_mismatch" : "none";
        }
        if (exhausted) { fallback_reason_ = "exhausted"; return nullptr; }
        if (ladder.empty()) return nullptr;
        return &ladder[current];
    }

    void observe(double now,double age,bool suppressed) {
        if (ladder.empty() || exhausted) return;
        if (now-last>500) {
            clear_window();
            good=bad=0;
        }
        last=now;
        if (!samples) start=now;
        ++samples;
        late+=age>max_age;
        rejected+=suppressed;
        if (now-start<1000 || samples<20) return;
        const bool over=late>.05*samples || rejected>max_reject*samples;
        bad=over ? bad+1 : 0;
        // Leave headroom for the measured cost of moving back up.
        good=(!over && !late && !rejected && current>0 &&
              ladder[current-1].age<.95*max_age) ? good+1 : 0;
        if (bad>=2 && current+1<ladder.size()) { ++current; bad=0; fallback_reason_ = "step_down"; }
        // With no remaining measured headroom hand back to ordinary Auto
        // until the controls change or the user cycles Auto.
        if (bad>=4) { exhausted=true; fallback_reason_ = "exhausted"; }
        if (good>=8) { --current; good=0; fallback_reason_ = current > 0 ? "step_down" : "none"; }
        clear_window();
    }
};
} // namespace pipeline
