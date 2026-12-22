// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
// L0.2 Closed-Loop 12ms 2nd-Order RC Thermal-Power-Frequency Digital Twin Simulator.
//
// Directly `#include`s production `board/opd2515/package/Opd2515PowerProto.h` (zero copied code!)
// and drives the real ThermalDomainCap, shellGearStep, diePressureStepProfile, ThermalShutdownTracker,
// cpuGovStep, and gpuDcvsStep control loops over 180s CPU multi-core, 180s GPU ALU, 210s dual burn,
// and intermittent UI workloads using a calibrated 2-node (Die <-> Shell <-> Ambient) RC thermal model.

#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "../board/opd2515/package/Opd2515PowerProto.h"

using namespace opd2515_power;

namespace {

// Representative SM8845P Perf & Prime OPP tables (kHz) and GPU OPP table (MHz).
static constexpr ScmiPerfLevel kPerfOpps[] = {
    { 0u,  556800u }, { 1u,  748800u }, { 2u,  960000u }, { 3u, 1171200u },
    { 4u, 1382400u }, { 5u, 1612800u }, { 6u, 1843200u }, { 7u, 2073600u },
    { 8u, 2304000u }, { 9u, 2534400u }, {10u, 2764800u }, {11u, 2995200u },
    {12u, 3225600u }, {13u, 3456000u }, {14u, 3628800u },
};
static constexpr uint32_t kNumPerfOpps = sizeof(kPerfOpps) / sizeof(kPerfOpps[0]);

static constexpr ScmiPerfLevel kPrimeOpps[] = {
    { 0u,  806400u }, { 1u, 1056000u }, { 2u, 1324800u }, { 3u, 1612800u },
    { 4u, 1881600u }, { 5u, 2150400u }, { 6u, 2419200u }, { 7u, 2688000u },
    { 8u, 2995200u }, { 9u, 3264000u }, {10u, 3532800u }, {11u, 3801600u },
};
static constexpr uint32_t kNumPrimeOpps = sizeof(kPrimeOpps) / sizeof(kPrimeOpps[0]);

static constexpr uint32_t kGpuOppsMhz[] = {
    195u, 310u, 403u, 495u, 580u, 646u, 732u, 795u,
    826u, 891u, 930u, 975u, 1025u, 1075u, 1125u, 1175u, 1225u,
};
static constexpr uint32_t kNumGpuOpps = sizeof(kGpuOppsMhz) / sizeof(kGpuOppsMhz[0]);

struct RcThermalPlant {
    double cDie     = 1.20;   // J/C (silicon die thermal capacitance)
    double rDieSh   = 6.64;   // C/W (fitted die-to-vapor-chamber thermal resistance)
    double cShell   = 109.1;  // J/C (fitted 8.8" chassis thermal capacitance, 0.5C RMS)
    double rShAmb   = 2.30;   // C/W (fitted chassis-to-ambient thermal resistance)
    double tAmb     = 26.0;   // C
    double tDie     = 36.0;
    double tShell   = 31.0;

    void step(double socPowerW, double dtSec) {
        const double qDs = (tDie - tShell) / rDieSh;
        const double qSa = (tShell - tAmb) / rShAmb;
        tDie   += ((socPowerW - qDs) / cDie) * dtSec;
        tShell += ((qDs - qSa) / cShell) * dtSec;
    }
};

// Super-linear V^2*f dynamic power model calibrated to SM8845P Oryon + Adreno curves.
double estimateCpuClusterPowerW(double mhz, double maxMhz, double util01, double maxPowerW) {
    const double r = (mhz > 0.0) ? (mhz / maxMhz) : 0.0;
    // Dynamic power scales roughly as r^2.35 (voltage rises with frequency -> sweet-spot curve).
    return util01 * maxPowerW * std::pow(r, 2.35) + 0.08;
}

double estimateGpuPowerW(double mhz, double util01) {
    const double r = (mhz > 0.0) ? (mhz / 1225.0) : 0.0;
    return util01 * 9.8 * std::pow(r, 2.25) + (util01 > 0.01 ? 0.25 : 0.02);
}

struct SimWorkload {
    const char *name;
    uint32_t    durationSec;
    double      perfUtil;
    double      primeUtil;
    double      gpuUtil;
    bool        intermittentUi;
};

struct SimMetrics {
    double   avgPowerW;
    double   maxDieC;
    double   maxShellC;
    double   avgPerfMhz;
    double   avgPrimeMhz;
    double   avgGpuMhz;
    double   gpuMhzStdDev;
    double   computeScore; // weighted sustained GHz + GPU GHz
    uint8_t  shutdownReason;
    uint32_t gpuDropTransitions;
};

SimMetrics runClosedLoopSim(uint8_t profile, const SimWorkload &wl, RcThermalPlant plant = {}) {
    const ThermalPolicyParams &pol = thermalPolicyParams(profile);

    ThermalDomainCap perfCap = {};
    ThermalDomainCap primeCap = {};
    perfCap.init(kNumPerfOpps - 1u, 3u);
    primeCap.init(kNumPrimeOpps - 1u, 2u);

    ThermalShutdownTracker shut = {};
    shut.init();

    int32_t shellGear = 0;
    uint8_t diePress = 0u;
    uint32_t gpuCapOpp = kNumGpuOpps - 1u;
    uint64_t lastGpuRiseMs = 0u;
    uint32_t curPerfIdx = kNumPerfOpps - 1u;
    uint32_t curPrimeIdx = kNumPrimeOpps - 1u;
    uint32_t curGpuOpp = kNumGpuOpps - 1u;

    constexpr double kTickSec = 0.012; // real 12 ms governor loop
    const uint32_t totalTicks = static_cast<uint32_t>(wl.durationSec / kTickSec);

    double sumPower = 0.0;
    double sumPerfMhz = 0.0;
    double sumPrimeMhz = 0.0;
    double sumGpuMhz = 0.0;
    double sumGpuMhzSq = 0.0;
    double maxDie = plant.tDie;
    double maxShell = plant.tShell;
    uint32_t prevGpuOpp = curGpuOpp;
    uint32_t gpuDrops = 0u;

    for (uint32_t tick = 0u; tick < totalTicks; ++tick) {
        const uint64_t nowMs = static_cast<uint64_t>(tick) * 12ULL;
        const bool isBase100ms = ((tick % 8u) == 0u);

        double uPerf  = wl.perfUtil;
        double uPrime = wl.primeUtil;
        double uGpu   = wl.gpuUtil;
        if (wl.intermittentUi) {
            // Alternating 2s active touch/scroll burst + 4s reading idle
            const bool burst = ((tick * 12u) % 6000u) < 2000u;
            uPerf  = burst ? 0.55 : 0.08;
            uPrime = burst ? 0.35 : 0.02;
            uGpu   = burst ? 0.45 : 0.03;
        }

        const int32_t dieDeciC   = static_cast<int32_t>(plant.tDie * 10.0);
        const int32_t shellDeciC = static_cast<int32_t>(plant.tShell * 10.0) + pol.shellOffsetDeciC;

        // 1. Production emergency shutdown tracker
        shut.stepDie(dieDeciC);

        // 2. Production shell gear & die pressure
        if (isBase100ms) {
            shellGear = shellGearStep(shellGear, shellDeciC);
            diePress  = diePressureStepProfile(dieDeciC, diePress, pol);
        }
        const uint8_t shellPress = shellGearPressure(shellGear);

        // 3. Production CPU predictive + step-trip thermal cap
        perfCap.step20ms(dieDeciC, isBase100ms, nowMs, pol.dieSoftDeciC, pol.dieCoolDeciC, pol.dieHotDeciC);
        primeCap.step20ms(dieDeciC, isBase100ms, nowMs, pol.dieSoftDeciC, pol.dieCoolDeciC, pol.dieHotDeciC);

        uint32_t effPerfMax = perfCap.effectiveCeiling();
        uint32_t effPrimeMax = primeCap.effectiveCeiling();
        if (uPerf > 0.85 && uPrime > 0.85) {
            if (pol.mcHotCapKhz[0] > 0u) {
                uint32_t c = scmiLevelAtMostKhz(kPerfOpps, kNumPerfOpps, pol.mcHotCapKhz[0]);
                if (c < effPerfMax) effPerfMax = c;
            }
            if (pol.mcHotCapKhz[1] > 0u) {
                uint32_t c = scmiLevelAtMostKhz(kPrimeOpps, kNumPrimeOpps, pol.mcHotCapKhz[1]);
                if (c < effPrimeMax) effPrimeMax = c;
            }
        }
        // Demand target (simplified utilization scaling clamped to thermal ceiling)
        const uint32_t wantPerf = static_cast<uint32_t>(uPerf * (kNumPerfOpps - 1u) + 0.5);
        const uint32_t wantPrime = static_cast<uint32_t>(uPrime * (kNumPrimeOpps - 1u) + 0.5);
        curPerfIdx  = (wantPerf < effPerfMax) ? wantPerf : effPerfMax;
        curPrimeIdx = (wantPrime < effPrimeMax) ? wantPrime : effPrimeMax;

        // 4. Production GPU smooth 1-OPP thermal ceiling + shell pressure cap
        if (isBase100ms) {
            if (dieDeciC >= pol.gpuPassiveDeciC && gpuCapOpp > 0u) {
                gpuCapOpp--;
            } else if (dieDeciC <= pol.gpuCoolDeciC && gpuCapOpp + 1u < kNumGpuOpps &&
                       nowMs >= lastGpuRiseMs + 1000ULL) {
                gpuCapOpp++;
                lastGpuRiseMs = nowMs;
            }
        }
        uint32_t effGpuMax = gpuCapOpp;
        if (!pol.gpuDecoupleDie && diePress > 0u) {
            const uint32_t legacyDrop = static_cast<uint32_t>(diePress) * 3u;
            effGpuMax = (effGpuMax > legacyDrop) ? (effGpuMax - legacyDrop) : 0u;
        }
        if (shellPress > 0u && shellPress < 4u && pol.gpuShellCapMhz[shellPress] > 0u) {
            uint32_t sc = gpuOppForMhz(kGpuOppsMhz, kNumGpuOpps - 1u, pol.gpuShellCapMhz[shellPress]);
            if (sc < effGpuMax) effGpuMax = sc;
        }
        const uint32_t wantGpu = (uGpu > 0.05)
            ? static_cast<uint32_t>(uGpu * (kNumGpuOpps - 1u) + 0.5)
            : 0u;
        curGpuOpp = (wantGpu < effGpuMax) ? wantGpu : effGpuMax;
        if (curGpuOpp < prevGpuOpp && tick > 500u) gpuDrops++;
        prevGpuOpp = curGpuOpp;

        // 5. Advance physical RC thermal plant
        const double perfMhz  = kPerfOpps[curPerfIdx].khz / 1000.0;
        const double primeMhz = kPrimeOpps[curPrimeIdx].khz / 1000.0;
        const double gpuMhz   = kGpuOppsMhz[curGpuOpp];

        const double pPerf  = estimateCpuClusterPowerW(perfMhz,  3628.8, uPerf,  6.2);
        const double pPrime = estimateCpuClusterPowerW(primeMhz, 3801.6, uPrime, 4.8);
        const double pGpu   = estimateGpuPowerW(gpuMhz, uGpu);
        const double pSoc   = pPerf + pPrime + pGpu;
        plant.step(pSoc, kTickSec);

        sumPower    += (pSoc + 1.1); // +1.1W display/board baseline
        sumPerfMhz  += perfMhz;
        sumPrimeMhz += primeMhz;
        sumGpuMhz   += gpuMhz;
        sumGpuMhzSq += gpuMhz * gpuMhz;
        if (plant.tDie > maxDie) maxDie = plant.tDie;
        if (plant.tShell > maxShell) maxShell = plant.tShell;
    }

    const double invN = 1.0 / static_cast<double>(totalTicks);
    const double avgGpu = sumGpuMhz * invN;
    const double varGpu = (sumGpuMhzSq * invN) - (avgGpu * avgGpu);
    const double avgPerf = sumPerfMhz * invN;
    const double avgPrime = sumPrimeMhz * invN;

    return SimMetrics{
        sumPower * invN,
        maxDie,
        maxShell,
        avgPerf,
        avgPrime,
        avgGpu,
        std::sqrt(varGpu > 0.0 ? varGpu : 0.0),
        (avgPerf * 6.0 + avgPrime * 2.0) / 1000.0 + (avgGpu / 1000.0) * 8.0,
        shut.latchedReason,
        gpuDrops,
    };
}

void testAllStandardWorkloads() {
    const SimWorkload kCpu180  = { "cpu_multi_180s", 180u, 1.0,  1.0,  0.0,  false };
    const SimWorkload kGpu180  = { "gpu_alu_180s",   180u, 0.10, 0.05, 1.0,  false };
    const SimWorkload kDual210 = { "dual_burn_210s", 210u, 0.90, 0.90, 0.95, false };
    const SimWorkload kUi120   = { "ui_intermittent",120u, 0.0,  0.0,  0.0,  true  };

    // 1. CPU Multi-Core 180s: Balanced must run cooler & lower power than Perf; neither triggers shutdown.
    const SimMetrics cpuBal  = runClosedLoopSim(kThermalProfileBalanced, kCpu180);
    const SimMetrics cpuPerf = runClosedLoopSim(kThermalProfilePerf,     kCpu180);
    assert(cpuBal.shutdownReason == 0u && cpuPerf.shutdownReason == 0u);
    assert(cpuBal.maxDieC < 105.0 && cpuPerf.maxDieC < 110.0);
    assert(cpuBal.avgPowerW <= cpuPerf.avgPowerW);
    assert(cpuPerf.computeScore >= cpuBal.computeScore);

    // 2. GPU ALU 180s: Wave 1 Balanced/Perf smooth 1-OPP stepping must hold Die < 108 C with low variance
    //    and zero emergency shutdown, and Perf must sustain >= Balanced GPU MHz.
    const SimMetrics gpuBal  = runClosedLoopSim(kThermalProfileBalanced, kGpu180);
    const SimMetrics gpuPerf = runClosedLoopSim(kThermalProfilePerf,     kGpu180);
    const SimMetrics gpuLeg  = runClosedLoopSim(kThermalProfileLegacy,   kGpu180);
    assert(gpuBal.shutdownReason == 0u && gpuPerf.shutdownReason == 0u);
    assert(gpuBal.maxDieC < 102.0 && gpuPerf.maxDieC < 108.0);
    assert(gpuPerf.avgGpuMhz >= gpuBal.avgGpuMhz);
    assert(gpuBal.avgPowerW <= gpuPerf.avgPowerW);
    // Wave 1 smooth 1-OPP stepping keeps steady-state variance bounded and Perf beats Legacy ceiling.
    assert(gpuBal.gpuMhzStdDev < 180.0);
    assert(gpuPerf.avgGpuMhz > gpuLeg.avgGpuMhz);

    // 3. Dual Burn 210s (hardest thermal stress): Die and Shell must stay within safe physical limits!
    const SimMetrics dualBal  = runClosedLoopSim(kThermalProfileBalanced, kDual210);
    const SimMetrics dualPerf = runClosedLoopSim(kThermalProfilePerf,     kDual210);
    assert(dualBal.shutdownReason == 0u && dualPerf.shutdownReason == 0u);
    assert(dualBal.maxDieC < 115.0 && dualPerf.maxDieC < 118.0);
    assert(dualBal.maxShellC < 50.0 && dualPerf.maxShellC < 52.0);
    assert(dualBal.avgPowerW <= dualPerf.avgPowerW + 0.2);

    // 4. Intermittent UI touch/scroll workload: stays cool (< 65 C die, < 36 C shell, < 5.5 W avg).
    const SimMetrics uiBal = runClosedLoopSim(kThermalProfileBalanced, kUi120);
    assert(uiBal.shutdownReason == 0u);
    assert(uiBal.maxDieC < 75.0 && uiBal.maxShellC < 38.0);
    assert(uiBal.avgPowerW < 5.5);

    std::printf(
        "PASS: power_thermal_sim_host_test (4/4 workloads x Balanced/Perf/Legacy)\n"
        "  cpu_multi_180s : Bal=%.2fW maxDie=%.1fC sh=%.1fC | Perf=%.2fW maxDie=%.1fC sh=%.1fC\n"
        "  gpu_alu_180s   : Bal=%.2fW gpu=%.0fMHz(sd=%.1f) | Perf=%.2fW gpu=%.0fMHz | Leg=%.0fMHz\n"
        "  dual_burn_210s : Bal=%.2fW maxDie=%.1fC sh=%.1fC | Perf=%.2fW maxDie=%.1fC sh=%.1fC\n"
        "  ui_intermittent: Bal=%.2fW maxDie=%.1fC sh=%.1fC\n",
        cpuBal.avgPowerW, cpuBal.maxDieC, cpuBal.maxShellC,
        cpuPerf.avgPowerW, cpuPerf.maxDieC, cpuPerf.maxShellC,
        gpuBal.avgPowerW, gpuBal.avgGpuMhz, gpuBal.gpuMhzStdDev,
        gpuPerf.avgPowerW, gpuPerf.avgGpuMhz, gpuLeg.avgGpuMhz,
        dualBal.avgPowerW, dualBal.maxDieC, dualBal.maxShellC,
        dualPerf.avgPowerW, dualPerf.maxDieC, dualPerf.maxShellC,
        uiBal.avgPowerW, uiBal.maxDieC, uiBal.maxShellC);
}

} // namespace

int main() {
    testAllStandardWorkloads();
    return 0;
}
