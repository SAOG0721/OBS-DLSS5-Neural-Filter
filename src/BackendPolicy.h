// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "Settings.h"
#include <array>
#include <optional>

namespace neural::detail {
// A cycle is an OBS video input identity, not a render request. This clock is
// shared by inference cadence and residual expiry, including dropped work.
struct InputClock {
    FrameKey key{};
    std::uint64_t serial=0,epoch=1,time=0;
    bool observed=false;
    bool observe(FrameKey current,std::uint64_t now,bool reset) noexcept {
        const bool changed=!observed || current.cycle!=key.cycle ||
            current.generation!=key.generation || current.inputRevision!=key.inputRevision;
        const bool discontinuity=observed && (current.generation!=key.generation ||
            current.inputRevision!=key.inputRevision || (changed &&
            (current.cycle<key.cycle || !temporalPair(time,now,false))));
        if (reset || discontinuity) ++epoch;
        if (changed) { ++serial; key=current; time=now; observed=true; }
        return changed;
    }
};
inline int safeMinimumPercent(Extent source) noexcept {
    for (int percent=25;percent<=100;percent+=5) {
        const Extent candidate{static_cast<unsigned>(static_cast<std::uint64_t>(source.width)*percent/100),
            static_cast<unsigned>(static_cast<std::uint64_t>(source.height)*percent/100)};
        if (safeExtent(candidate)) return percent;
    }
    return 100;
}
struct AdaptiveResolution {
    static constexpr unsigned kTierCount=16;
    struct FailedTier {
        double referenceWork=0,referenceScalable=0,referenceBusyRate=0;
        unsigned retryWindows=0;
        bool blocked=false;
    };
    struct Trial {
        int from=100,to=100;
        bool up=false;
        double baselineWork=0,baselineScalable=0,baselineAge=0,baselineBusyRate=0;
        double baselineGpuBusy=-1.0,baselineJitter=1.0;
        bool baselineGpuKnown=false,baselineJitterKnown=false;
        unsigned windows=0,good=0,bad=0;
    };
    int percent=100,proposal=100;
    unsigned cycles=0,samples=0,headroomWindows=0;
    std::uint64_t lastCycle=0,lastCompleted=0,previousBusy=0;
    double totalMs=0,totalScalableMs=0,totalFixedMs=0;
    double totalGpuBusySum=0;
    unsigned gpuBusySamples=0;
    std::array<double,64> jitterSamples{};
    unsigned jitterCount=0;
    std::optional<Trial> trial,pendingTrial;
    std::array<FailedTier,kTierCount> failedDown{},failedUp{};
    bool restoring=false;
    std::string reason="manual";
    static unsigned tierIndex(int value) noexcept {
        return static_cast<unsigned>(std::clamp((value-25)/5,0,static_cast<int>(kTierCount-1)));
    }
    void clearWindow() noexcept {
        cycles=samples=0; totalMs=totalScalableMs=totalFixedMs=0;
        totalGpuBusySum=0; gpuBusySamples=0; jitterCount=0;
    }
    void invalidateMeasurements(const char* why="measurements reset") {
        clearWindow(); headroomWindows=0;
        trial.reset(); pendingTrial.reset();
        failedDown={}; failedUp={}; restoring=false;
        proposal=percent;
        reason=why;
    }
    void switched(int value) noexcept {
        const bool wasRestoring=restoring;
        percent=proposal=value; clearWindow();
        if (wasRestoring) {
            restoring=false; trial.reset(); pendingTrial.reset(); headroomWindows=0;
            reason="restored "+std::to_string(value)+"%";
            return;
        }
        if (pendingTrial && pendingTrial->to==value) {
            trial=pendingTrial; pendingTrial.reset();
            reason=(trial->up ? "verifying upgrade " : "verifying trial ")+std::to_string(value)+"%";
        } else {
            trial.reset(); pendingTrial.reset(); headroomWindows=0;
            reason="active "+std::to_string(value)+"%";
        }
    }
    // Sampling is keyed to completed full observations and independent input
    // cycles. Preview polling never changes the measurement window.
    // Optional telemetry hooks:
    // - scalableLightMs < 0 splits lightMs proportionally (never 100% fixed).
    // - totalGpuBusyPercent < 0 means GPU busy telemetry is unavailable.
    // - intervalJitterRatio >= 1.25 activates Magpie 0.7.x jitter pressure/guard.
    void observe(std::uint64_t cycle,Extent source,const Settings& settings,
                 std::uint64_t complete,double fullMs,double lightMs,
                 std::uint64_t busy,double outputAgeMs,
                 double scalableFullMs=-1.0,double fixedFullMs=0.0,
                 double scalableLightMs=-1.0,
                 double totalGpuBusyPercent=-1.0,
                 double intervalJitterRatio=1.0) {
        if (!(settings.scaling && settings.resolutionControl==0)) {
            if (reason!="manual") invalidateMeasurements("manual");
            else { proposal=percent; clearWindow(); headroomWindows=0; }
            return;
        }
        if (cycle==lastCycle) return;
        lastCycle=cycle; ++cycles;
        if (std::isfinite(totalGpuBusyPercent) && totalGpuBusyPercent>=0.0) {
            totalGpuBusySum+=std::clamp(totalGpuBusyPercent,0.0,100.0);
            ++gpuBusySamples;
        }
        if (std::isfinite(intervalJitterRatio) && intervalJitterRatio>0.0 && jitterCount<jitterSamples.size()) {
            jitterSamples[jitterCount++]=intervalJitterRatio;
        }
        if (complete!=lastCompleted && fullMs>0) {
            const double interval=settings.processingMode ? settings.updateInterval : 1.0;
            const double lightWeight=settings.processingMode ? (interval-1.0)/interval : 0.0;
            const double scalable=scalableFullMs>=0.0 ? scalableFullMs : fullMs;
            const double fixed=scalableFullMs>=0.0 ? std::max(0.0,fixedFullMs) : 0.0;
            double lightScalable=0.0,lightFixed=0.0;
            if (settings.processingMode && lightMs>0.0) {
                if (scalableLightMs>=0.0) {
                    lightScalable=std::clamp(scalableLightMs,0.0,lightMs);
                    lightFixed=std::max(0.0,lightMs-lightScalable);
                } else if (scalableFullMs>=0.0) {
                    const double ratio=fullMs>0.0 ? std::clamp(scalable/fullMs,0.0,1.0) : 0.5;
                    lightScalable=lightMs*ratio;
                    lightFixed=lightMs-lightScalable;
                } else {
                    lightScalable=lightMs;
                    lightFixed=0.0;
                }
            }
            totalMs+=fullMs/interval+lightMs*lightWeight;
            totalScalableMs+=scalable/interval+lightScalable*lightWeight;
            totalFixedMs+=fixed/interval+lightFixed*lightWeight;
            ++samples; lastCompleted=complete;
        }
        if (cycles<24 || samples<4 || proposal!=percent) return;
        const double avgWork=totalMs/samples;
        const double avgScalable=totalScalableMs/samples;
        const double avgFixed=totalFixedMs/samples;
        const double budget=1000.0/std::clamp(static_cast<double>(settings.targetFps),1.0,240.0);
        const auto busyDelta=busy>=previousBusy ? busy-previousBusy : 0;
        const double busyRate=static_cast<double>(busyDelta)/cycles;
        const bool totalGpuKnown=gpuBusySamples>0;
        const double avgGpuBusy=totalGpuKnown ? totalGpuBusySum/gpuBusySamples : -1.0;
        const bool jitterKnown=jitterCount>0;
        double jitterP90=1.0;
        if (jitterKnown) {
            const unsigned nth=static_cast<unsigned>(std::ceil(static_cast<double>(jitterCount)*0.9))-1u;
            std::nth_element(jitterSamples.begin(),jitterSamples.begin()+nth,jitterSamples.begin()+jitterCount);
            jitterP90=jitterSamples[nth];
        }
        const bool gpuSaturated=totalGpuKnown && avgGpuBusy>=94.0 && avgScalable>=1.0 &&
            (busyRate>=0.05 || (jitterKnown && jitterP90>=1.25) || avgGpuBusy>=96.0);
        const bool jitterPressure=jitterKnown && jitterP90>=1.25 && avgScalable>=budget*0.12 &&
            (avgWork>budget*0.70 || busyDelta>0 || (totalGpuKnown && avgGpuBusy>=88.0));
        const bool pressure=avgWork>budget*.85 || busyDelta>cycles/3 || outputAgeMs>budget*3 ||
            gpuSaturated || jitterPressure;
        const bool gpuBusyAllowsUpgrade=!totalGpuKnown || avgGpuBusy<82.0;
        const bool jitterAllowsUpgrade=!jitterKnown || jitterP90<1.25;
        const bool headroom=avgWork<budget*.58 && busyDelta==0 && outputAgeMs<budget*2 &&
            gpuBusyAllowsUpgrade && jitterAllowsUpgrade;
        const bool fixedBottleneck=pressure && !gpuSaturated && !jitterPressure &&
            busyDelta<=cycles/3 && outputAgeMs<=budget*3 &&
            avgScalable<budget*.25 && avgFixed>budget*.65;
        const int minimum=safeMinimumPercent(source);

        if (trial) {
            auto& t=*trial;
            ++t.windows;
            if (!t.up) {
                const bool telemetryRelief=
                    (t.baselineGpuKnown && totalGpuKnown && t.baselineGpuBusy-avgGpuBusy>=3.5) ||
                    (t.baselineJitterKnown && jitterKnown && t.baselineJitter>=1.25 &&
                        (t.baselineJitter-jitterP90)/t.baselineJitter>=0.15);
                const bool benefit=
                    (t.baselineWork-avgWork>=std::max(0.35,t.baselineWork*.04)) ||
                    (t.baselineScalable-avgScalable>=std::max(0.35,t.baselineScalable*.05)) ||
                    (busyRate<=t.baselineBusyRate*.75-0.04) ||
                    (outputAgeMs<=t.baselineAge-budget*.25) ||
                    telemetryRelief;
                if (benefit) { ++t.good; t.bad=0; }
                else { ++t.bad; t.good=0; }
                if (headroom && avgWork<t.baselineWork*.65) ++headroomWindows;
                else if (!headroom) headroomWindows=0;

                if (t.good>=2) {
                    const int acceptedFrom=t.from;
                    if (!headroom || avgWork>=t.baselineWork*.80)
                        failedUp[tierIndex(acceptedFrom)]={avgWork,avgScalable,busyRate,0,true};
                    trial.reset();
                    reason="trial accepted "+std::to_string(percent)+"%";
                } else if (t.bad>=2 || t.windows>=4) {
                    failedDown[tierIndex(t.to)]={t.baselineWork,t.baselineScalable,t.baselineBusyRate,0,true};
                    restoring=true; proposal=t.from; headroomWindows=0;
                    reason="trial no benefit; restoring "+std::to_string(t.from)+"%";
                } else {
                    reason="verifying trial "+std::to_string(percent)+"%";
                }
            } else {
                const bool passed=!pressure;
                if (passed) { ++t.good; t.bad=0; }
                else { ++t.bad; t.good=0; }
                if (t.good>=2) {
                    trial.reset(); headroomWindows=0;
                    reason="upgrade accepted "+std::to_string(percent)+"%";
                } else if (t.bad>=2 || t.windows>=4) {
                    failedUp[tierIndex(t.to)]={t.baselineWork,t.baselineScalable,t.baselineBusyRate,0,true};
                    restoring=true; proposal=t.from; headroomWindows=0;
                    reason="upgrade overloaded; restoring "+std::to_string(t.from)+"%";
                } else {
                    reason="verifying upgrade "+std::to_string(percent)+"%";
                }
            }
            previousBusy=busy; clearWindow();
            return;
        }

        if (percent>minimum) {
            auto& down=failedDown[tierIndex(std::max(minimum,percent-5))];
            if (down.blocked) {
                const bool worsened=pressure && (
                    avgWork>down.referenceWork*1.12+.35 ||
                    avgScalable>down.referenceScalable*1.15+.35 ||
                    busyRate>down.referenceBusyRate+.08);
                if (worsened) {
                    if (++down.retryWindows>=2) down={};
                } else down.retryWindows=0;
            }
        }
        if (percent<100) {
            auto& up=failedUp[tierIndex(percent+5)];
            if (up.blocked) {
                const bool eased=headroom && avgWork<up.referenceWork*.80;
                if (eased) {
                    if (++up.retryWindows>=2) up={};
                } else up.retryWindows=0;
            }
        }

        if (fixedBottleneck) {
            headroomWindows=0;
            reason="fixed-bottleneck; keeping "+std::to_string(percent)+"%";
        } else if (pressure && percent>minimum) {
            const int candidate=std::max(minimum,percent-5);
            headroomWindows=0;
            if (!failedDown[tierIndex(candidate)].blocked) {
                pendingTrial=Trial{percent,candidate,false,avgWork,avgScalable,outputAgeMs,busyRate,
                    avgGpuBusy,jitterP90,totalGpuKnown,jitterKnown,0,0,0};
                proposal=candidate;
                reason="over budget; warming "+std::to_string(proposal)+"%";
            } else {
                reason="retry blocked; keeping "+std::to_string(percent)+"%";
            }
        } else if (headroom && percent<100) {
            const int candidate=percent+5;
            if (!failedUp[tierIndex(candidate)].blocked) {
                if (++headroomWindows>=5) {
                    pendingTrial=Trial{percent,candidate,true,avgWork,avgScalable,outputAgeMs,busyRate,
                        avgGpuBusy,jitterP90,totalGpuKnown,jitterKnown,0,0,0};
                    proposal=candidate; headroomWindows=0;
                    reason="sustained headroom; warming "+std::to_string(proposal)+"%";
                } else {
                    reason="measuring headroom "+std::to_string(percent)+"%";
                }
            } else {
                headroomWindows=0;
                reason="upgrade blocked; keeping "+std::to_string(percent)+"%";
            }
        } else {
            if (!headroom) headroomWindows=0;
            reason=percent==minimum && pressure ? "minimum safe extent" : "measuring "+std::to_string(percent)+"%";
        }
        previousBusy=busy; clearWindow();
    }
};
} // namespace neural::detail
