#include "Animation/AnimNode/KMAnimNode_SegmentLeg.h"
#include "Animation/AnimInstance.h"
#include "Components/SkeletalMeshComponent.h"
#include "GameFramework/Actor.h"
#include "Engine/World.h"
#include "DrawDebugHelpers.h"
#include "Animation/AnimInstanceProxy.h"

namespace
{
    constexpr float FoldStartRatio = 0.95f;
    constexpr float FoldFullRatio = 0.55f;
    constexpr float MaxTurnFoldAngle = 30.f;
    constexpr float TurnFoldStrength = 0.5f;
    constexpr float LegClearanceRatio = 0.15f;
    constexpr float StrideLimitRatio = 0.8f;
    constexpr float MinWalkSpeed = 5.f;
    constexpr float WalkBlendSpeed = 8.f;
    constexpr double MaxFallbackDisplacement = 300.0;
    constexpr double MaxFallbackSpeed = 3000.0;
    constexpr float GroundHeightDeadZone = 2.f;
    constexpr float GroundHysteresis = 5.f;
    constexpr float GroundSwitchConfirmTime = 0.05f;
    constexpr float MaxBodyRiseSpeed = 300.f;
    constexpr float MaxBodyFallSpeed = 300.f;
    constexpr float GroundMissHoldTime = 0.15f;
    constexpr int32 SpineSmoothingIterations = 3;
    // Store only a scalar world-Z correction relative to the procedural target.
    // When trace support disappears, fade that scalar; never retain world XY.
    void UpdateHeightOnlyCorrection(double dt, double blendTime, double smoothingTime,
        bool bHit, double desiredHeight, double& correction, double& alpha, uint8& valid)
    {
        const double safeDt = FMath::Max(0.0, dt);
        const double blendStep = blendTime > UE_SMALL_NUMBER ? safeDt/blendTime : 1.0;
        const double goal = bHit ? 1.0 : 0.0;
        alpha = FMath::Clamp(alpha + FMath::Clamp(goal - alpha, -blendStep, blendStep), 0.0, 1.0);
        if (bHit)
        {
            const double weight = valid != 0 && smoothingTime > UE_SMALL_NUMBER
                ? 1.0 - FMath::Exp(-safeDt/smoothingTime) : 1.0;
            correction = FMath::Lerp(correction, desiredHeight, weight);
            valid = 1;
        }
        else if (alpha <= UE_SMALL_NUMBER)
        {
            correction = 0.0;
            valid = 0;
        }
    }


    constexpr int32 MaxSurfaceBaseProbes = 160;
    constexpr int32 MaxSurfaceRefineTraces = 32;

    // Minimal slope-bounded majorant. Never smooth a high ledge downward:
    // propagating its height before and after the edge creates a safe ramp.
    void BoundSurfaceSlope(const TArray<FKMSegmentSurfaceProbe>& probes,
        TArray<double>& heights, double maxSlope)
    {
        for (int32 index = 1; index < heights.Num(); ++index)
        {
            const double gap = probes[index].GuideDistance-probes[index-1].GuideDistance;
            heights[index] = FMath::Max(heights[index], heights[index-1]-maxSlope*gap);
        }
        for (int32 index = heights.Num()-2; index >= 0; --index)
        {
            const double gap = probes[index+1].GuideDistance-probes[index].GuideDistance;
            heights[index] = FMath::Max(heights[index], heights[index+1]-maxSlope*gap);
        }
    }

    bool BuildSurfaceRoute(const TArray<FKMSegmentSurfaceProbe>& probes,
        double clearance, double edgeMargin, double maxSlope, TArray<FVector>& route)
    {
        route.Reset();
        if (probes.Num() < 2) return false;
        TArray<double> heights;
        heights.SetNum(probes.Num());
        for (int32 index = 0; index < probes.Num(); ++index)
        {
            if (probes[index].bHit == false || (index > 0
                && probes[index].GuideDistance-probes[index-1].GuideDistance <= UE_SMALL_NUMBER)) return false;
            heights[index] = probes[index].GroundZ;
            // A continuous padded slope envelope rather than a binary
            // neighbor window. Crossing a sample boundary cannot suddenly
            // remove a full height step. The bounded probe budget keeps
            // this quadratic pass small.
            for (int32 other = 0; other < probes.Num(); ++other)
            {
                if (probes[other].bHit == false) return false;
                const double gap = FMath::Abs(probes[index].GuideDistance-probes[other].GuideDistance);
                const double lifted = probes[other].GroundZ-maxSlope*FMath::Max(0.0,gap-edgeMargin);
                heights[index] = FMath::Max(heights[index],lifted);
            }
            heights[index] += clearance;
        }
        BoundSurfaceSlope(probes, heights, maxSlope);
        // Conservative smoothing: soften concave ramp joins without cutting
        // through a convex ledge or lowering the sampled ground envelope.
        for (int32 pass = 0; pass < 2; ++pass)
        {
            const TArray<double> previous = heights;
            for (int32 index = 1; index < heights.Num()-1; ++index)
            {
                const double span = probes[index+1].GuideDistance-probes[index-1].GuideDistance;
                const double alpha = (probes[index].GuideDistance-probes[index-1].GuideDistance)/span;
                const double across = FMath::Lerp(previous[index-1], previous[index+1], alpha);
                heights[index] = FMath::Max(previous[index], FMath::Lerp(previous[index], across, 0.5));
            }
        }
        BoundSurfaceSlope(probes, heights, maxSlope);
        route.SetNum(probes.Num());
        for (int32 index = 0; index < probes.Num(); ++index)
        {
            route[index] = probes[index].Guide;
            route[index].Z = heights[index];
        }
        return true;
    }

    // Exact straight-line link length, not just equal distance on a curve.
    // Start inside the sphere centered at the previous segment; take the
    // first intersection while walking toward the tail of the polyline.
    bool AdvanceSurfaceLink(const TArray<FVector>& route, const FVector& start,
        double length, int32& segment, FVector& result)
    {
        if (length <= UE_SMALL_NUMBER)
        {
            result = start;
            return true;
        }
        FVector cursor = start;
        while (segment+1 < route.Num())
        {
            const FVector end = route[segment+1];
            const FVector direction = end-cursor;
            const FVector offset = cursor-start;
            const double aa = direction.SizeSquared();
            if (aa > UE_SMALL_NUMBER && (end-start).SizeSquared() >= length*length)
            {
                const double bb = FVector::DotProduct(offset, direction);
                const double cc = offset.SizeSquared()-length*length;
                const double root = FMath::Sqrt(FMath::Max(0.0, bb*bb-aa*cc));
                const double t = FMath::Clamp((-bb+root)/aa, 0.0, 1.0);
                result = cursor+direction*t;
                if (t >= 1.0-1.e-9) ++segment;
                return true;
            }
            cursor = end;
            ++segment;
        }
        return false;
    }

    bool FitSurfaceChain(const TArray<FKMSegmentSurfaceProbe>& probes,
        const TArray<FVector>& route, const TArray<FVector>& original,
        double maxError, TArray<FVector>& result)
    {
        result.Reset();
        if (original.Num() < 2 || route.Num() != probes.Num() || route.Num() < 2) return false;
        FVector heading = original[1]-original[0];
        heading.Z = 0.0;
        heading = heading.GetSafeNormal();
        if (heading.IsNearlyZero()) return false;
        double best = TNumericLimits<double>::Max();
        int32 segment = INDEX_NONE;
        double bestAlpha = 0.0;
        // Project the current incoming head onto only the local head region,
        // not an unrelated loop of the tail or a stale reversed path.
        for (int32 index = 0; index < route.Num()-1; ++index)
        {
            if (probes[index].GuideDistance > maxError*2.0
                || probes[index+1].GuideDistance < -maxError*2.0) continue;
            FVector d = route[index+1]-route[index]; d.Z = 0.0;
            const double squared = d.SizeSquared();
            if (squared <= UE_SMALL_NUMBER || FVector::DotProduct(d.GetSafeNormal(), heading) < 0.5) continue;
            FVector diff = original[0]-route[index]; diff.Z=0.0;
            const double alpha = FMath::Clamp(FVector::DotProduct(diff,d)/squared, 0.0, 1.0);
            const double error = (diff-d*alpha).SizeSquared();
            if (error < best)
            {
                best=error; segment=index; bestAlpha=alpha;
            }
        }
        if (segment == INDEX_NONE || best > maxError*maxError) return false;
        result.Add(FMath::Lerp(route[segment], route[segment+1], bestAlpha));
        if (bestAlpha >= 1.0-1.e-9) ++segment;
        for (int32 index = 1; index < original.Num(); ++index)
        {
            FVector next;
            if (AdvanceSurfaceLink(route, result.Last(), FVector::Dist(original[index-1],original[index]), segment, next) == false)
            {
                result.Reset();
                return false;
            }
            result.Add(next);
        }
        return true;
    }

    constexpr float MaxFootHeightSpeed = 600.f;
    constexpr float FootHeightInterpSpeed = 15.f;

    // Resample the four original authored shape keys along the actual chain.
    // At four joints this is identical to the legacy indexing; the last
    // joint always receives the Tip value, including on a three-joint rig.
    double SampleLegProfile(const double (&values)[4], int32 jointIndex, int32 jointCount)
    {
        const double position = 3.0 * static_cast<double>(jointIndex) / static_cast<double>(jointCount - 1);
        const int32 lower = FMath::Clamp(FMath::FloorToInt(position), 0, 3);
        const int32 upper = FMath::Min(lower + 1, 3);
        return FMath::Lerp(values[lower], values[upper], position - lower);
    }

    double WrapLegPhase(double phase)
    {
        const double wrapped = FMath::Fmod(phase, 1.0);
        return wrapped < 0.0 ? FMath::Min(wrapped + 1.0, 1.0 - 1.e-12) : wrapped;
    }

    double GetLegPhase(const FKMSegmentLegRuntime& leg, const FKMSegmentLegSettings& settings, double masterPhase)
    {
        const double direction = settings.WaveHeadToTail ? 1.0 : -1.0;
        const double waveOffset = direction * leg.BodyDistanceAlpha
            * FMath::Clamp(static_cast<double>(settings.BodyWaveCycles), 0.1, 6.0);
        const double leftPhase = WrapLegPhase(masterPhase - waveOffset);
        if (leg.bLeft == true)
        {
            return leftPhase;
        }
        if (settings.StrictAlternatingGait == true)
        {
            // The branch also avoids floating-point rounding at the 0/1
            // boundary changing the side's swing/stance classification.
            return leftPhase < 0.5 ? FMath::Min(leftPhase + 0.5, 1.0 - 1.e-12)
                : leftPhase - 0.5;
        }
        return WrapLegPhase(leftPhase + static_cast<double>(settings.LeftRightPhaseOffset) / 360.0);
    }

    double GetSwingFraction(const FKMSegmentLegSettings& settings)
    {
        return settings.StrictAlternatingGait ? 0.5
            : FMath::Clamp(1.0 - static_cast<double>(settings.StanceRatio), 0.05, 0.90);
    }

    double GetOrganicStrength(const FKMSegmentLegSettings& settings)
    {
        return settings.StrictAlternatingGait ? 0.0
            : FMath::Clamp(static_cast<double>(settings.OrganicStrength), 0.0, 1.0);
    }

    // Hold at the lifted apex without discontinuity in the foot trajectory.
    // The normalized pose progress is still exactly 0 and 1 at contact boundaries.
    double GetSwingProgress(double progress, double hoverFraction)
    {
        if (hoverFraction <= 0.0)
        {
            return progress;
        }
        constexpr double apex = 0.40;
        const double start = apex * (1.0 - hoverFraction);
        const double end = start + hoverFraction;
        if (progress < start)
        {
            return progress / (1.0 - hoverFraction);
        }
        if (progress <= end)
        {
            return apex;
        }
        return (progress - hoverFraction) / (1.0 - hoverFraction);
    }

    // A stable random value for a signed cycle index (negative cycles occur
    // during initial wave offsets). Unsigned arithmetic intentionally wraps.
    double HeavyCycleNoise(int32 pairIndex, uint32 cycle, uint32 channel)
    {
        uint32 value = static_cast<uint32>(pairIndex)*0x9e3779b9u
            + cycle*0x27d4eb2du + channel*0x85ebca6bu + 0xc2b2ae35u;
        value = (value ^ (value >> 16))*0x85ebca6bu;
        value = (value ^ (value >> 13))*0xc2b2ae35u;
        value ^= value >> 16;
        return 2.0*static_cast<double>(value & 0x00ffffffu)/16777216.0 - 1.0;
    }

    double HeavyCycleBoundary(const FKMSegmentLegRuntime& leg, int32 cycle, double strength)
    {
        const uint32 seed = static_cast<uint32>(cycle);
        // Same-cycle paired feet share the larger variation. A much smaller
        // side-specific term permits natural asymmetry around the 180-degree offset.
        const double pair = 0.027*HeavyCycleNoise(leg.PairIndex, seed, 1u);
        const double side = 0.014*HeavyCycleNoise(leg.PairIndex, seed, leg.bLeft ? 2u : 3u);
        return static_cast<double>(cycle) + (pair + side)*strength;
    }

    // Center the actual forward reach inside the longer airborne interval.
    // Its window is shorter than half a master cycle, so paired legs advance
    // alternately even though both may be airborne at the same time.
    double GetHeavyReachProgress(double progress, double swing)
    {
        const double halfWidth = FMath::Min(0.35, 0.18/swing);
        return FMath::SmoothStep(0.5 - halfWidth, 0.5 + halfWidth, progress);
    }

    double Smoother01(double value)
    {
        const double t = FMath::Clamp(value, 0.0, 1.0);
        return t*t*t*(t*(t*6.0 - 15.0) + 10.0);
    }

    double SmoothRange(double a, double b, double value)
    {
        return Smoother01((value - a)/FMath::Max(1.e-6, b - a));
    }

    // Independent first-step recovery: lift before moving the horizontal
    // target, then converge continuously to the ordinary moving gait.
    double GetRestHandoffWakeAlpha(double progress)
    {
        return SmoothRange(0.18, 0.92, progress);
    }

    double GetRestHandoffWakeLift(double progress)
    {
        return SmoothRange(0.0, 0.30, progress)*(1.0-SmoothRange(0.58, 1.0, progress));
    }

    double GetRestHandoffSeparationAlpha(double progress)
    {
        return SmoothRange(0.20, 0.90, progress);
    }

    double PolishedHeavyReach(double progress, double swing, double smoothness)
    {
        // Retain a concentrated central reach, but ease out of the rear
        // anchor earlier and finish with zero endpoint velocity.
        return FMath::Lerp(GetHeavyReachProgress(progress, swing),
            Smoother01(progress), FMath::Clamp(smoothness, 0.0, 1.0));
    }

    double VelocityStanceTravel(double speed, double frequency, double stance, double cap)
    {
        if (frequency <= 1.e-6) return 0.0;
        return FMath::Clamp(speed*stance/frequency, 0.0, FMath::Max(0.0, cap));
    }

    // Signed wrap-safe cycle offset; cycles are uint32 because the nominal
    // Heavy clock can start on either side of zero.
    double RelativeCyclePhase(uint32 serial, double phase, uint32 nominalSerial, double nominalPhase)
    {
        return static_cast<double>(static_cast<int32>(serial - nominalSerial)) + phase - nominalPhase;
    }

    // Only release a stance whose hip is moving away from its fixed foot.
    // A frontward extended foot moving toward the body must be allowed to load.
    bool IsAdaptiveReleaseCandidate(double currentRatio, double predictedRatio, double trendRatio,
        double threshold, bool& bUrgent)
    {
        const bool bMovingAway = trendRatio > currentRatio + 1.e-4;
        bUrgent = currentRatio >= 1.0
            || (bMovingAway && (currentRatio >= 0.97 || predictedRatio >= 0.99));
        return bUrgent || (bMovingAway && FMath::Max(currentRatio, predictedRatio) >= threshold);
    }

    double AdvanceAdaptivePhase(double phase, double swing, double advance, double gap)
    {
        if (phase < swing)
        {
            // A hitch cannot skip the touchdown. Do not speed up an active
            // swing just to synchronize with the master.
            return FMath::Min(swing, phase + FMath::Max(0.0, advance));
        }
        // Rejoin the travelling wave gradually during stance only. A positive
        // gap means this leg began its recovery early.
        const double rateScale = FMath::Clamp(1.0 - 3.0*gap, 0.25, 1.5);
        return FMath::Min(1.0 - 1.e-9, phase + FMath::Max(0.0, advance)*rateScale);
    }

    enum class EClusterReleaseAction : uint8 { None, Hold, Release };

    EClusterReleaseAction EvaluateClusterRelease(double now, double& firstRequest, double& releaseTime,
        double& lastRelease, bool bRequested, bool bUrgent, bool bCanRelease, int32 confirmed, int32 expected, int32 depth, double frequency)
    {
        if (bRequested || bUrgent)
        {
            if (firstRequest < 0.0) firstRequest = now;
        }
        if (firstRequest < 0.0) return EClusterReleaseAction::None;
        // At higher cadence, waiting consumes less wall time. Even with a
        // missing follower, a group cannot hold indefinitely.
        const double maxWait = FMath::Clamp((0.45 + 0.20*FMath::Max(0, expected - 2))/FMath::Max(0.1, frequency), 0.035, 0.25);
        const double interval = FMath::Clamp(0.09/FMath::Max(0.1, frequency), 0.008, 0.03);
        if (releaseTime < 0.0 && (bUrgent || confirmed >= expected || now - firstRequest >= maxWait))
            releaseTime = now;
        if (bUrgent)
        {
            lastRelease = now;
            return EClusterReleaseAction::Release;
        }
        if (bCanRelease && releaseTime >= 0.0 && now + 1.e-6 >= releaseTime + interval*FMath::Max(0, depth)
            && (lastRelease < 0.0 || now + 1.e-6 >= lastRelease + interval))
        {
            lastRelease = now;
            return EClusterReleaseAction::Release;
        }
        // Not-yet-due members may continue their normal loading phase; only
        // a requested lift is held at its last valid stance.
        return bRequested ? EClusterReleaseAction::Hold : EClusterReleaseAction::None;
    }

    double RearRecoveryFactor(double rearLag, double limit, double maxFactor)
    {
        return FMath::Lerp(1.0, FMath::Max(1.0, maxFactor),
            SmoothRange(0.04, FMath::Max(0.05, limit), rearLag));
    }

    double WarpRecoveryTime(double progress, double factor)
    {
        const double t = FMath::Clamp(progress, 0.0, 1.0);
        return 1.0 - FMath::Pow(1.0 - t, FMath::Max(1.0, factor));
    }

    bool IsRearReleaseCandidate(double currentRear, double predictedRear, double limit,
        bool bEmergency, bool& bUrgent)
    {
        // Direction is defined by actual travel: a foot in front has a
        // negative signed lag, and never triggers this rule.
        bUrgent = bEmergency && (currentRear >= limit || predictedRear >= limit + 0.08);
        return bUrgent || FMath::Max(currentRear, predictedRear) >= limit;
    }

    double CatchUpProgress(double previous, double base, double required, double travel,
        double localSpeed, double multiplier, double dt, double phase)
    {
        // The geometric catch-up term may only advance an airborne path,
        // never move it backward or teleport it to the hip. Fade correction
        // in after toe-off and out before touchdown.
        const double gate = SmoothRange(0.0, 0.14, phase)*(1.0 - SmoothRange(0.78, 1.0, phase));
        const double budget = travel > 1.e-6
            ? FMath::Max(0.0, localSpeed)*FMath::Max(0.0, multiplier - 1.0)*dt*gate/travel : 0.0;
        const double bounded = FMath::Min(required, previous + budget);
        return FMath::Clamp(FMath::Max(FMath::Max(previous, base), bounded), 0.0, 1.0);
    }

    double SafeLegScale(float Value)
    {
        return FMath::IsFinite(Value) ? FMath::Clamp(static_cast<double>(Value), 0.1, 2.0) : 1.0;
    }

    // Component-space handedness. Preserve the incoming signed scale; never
    // infer mirror signs from the leg name or force them positive.
    int32 ScaleHandedness(const FVector& S)
    {
        const double D = S.X * S.Y * S.Z;
        return !FMath::IsFinite(D) || FMath::Abs(D) <= UE_SMALL_NUMBER ? 0 : (D < 0.0 ? -1 : 1);
    }

    // Limit a prospective step in the body tangent plane. Preserve height
    // whenever the radial budget allows it; never use this on a locked foot.
    FVector LimitFreeFootReach(const FVector& point, const FVector& hip,
        const FVector& up, double minReach, double maxReach)
    {
        const double radius = FMath::Max(minReach, maxReach);
        const FVector delta = point - hip;
        if (delta.SizeSquared() <= FMath::Square(radius))
        {
            return point;
        }
        const double height = FVector::DotProduct(delta, up);
        const double clampedHeight = FMath::Clamp(height, -radius, radius);
        const FVector planar = delta - up*height;
        const double planarRadius = FMath::Sqrt(FMath::Max(0.0, radius*radius - clampedHeight*clampedHeight));
        return hip + up*clampedHeight + planar.GetClampedToMaxSize(planarRadius);
    }

    FVector SafePlaneDirection(const FVector& Direction, const FVector& Up, const FVector& Fallback)
    {
        FVector Result = FVector::VectorPlaneProject(Direction, Up).GetSafeNormal();
        if (Result.IsNearlyZero())
        {
            Result = FVector::VectorPlaneProject(Fallback, Up).GetSafeNormal();
        }
        return Result;
    }
}

FKMAnimNode_SegmentLeg::FKMAnimNode_SegmentLeg()
{
    BalancedDetails = MakePreset(EKMSegmentLegPreset::Balanced);
    HeavyDetails = MakePreset(EKMSegmentLegPreset::Heavy);
    CrawlingDetails = MakePreset(EKMSegmentLegPreset::Crawling);
    AgileDetails = MakePreset(EKMSegmentLegPreset::Agile);
}

FKMSegmentLegSettings FKMAnimNode_SegmentLeg::MakePreset(EKMSegmentLegPreset InPreset)
{
    FKMSegmentLegSettings S;
    switch (InPreset)
    {
    case EKMSegmentLegPreset::Heavy:
        S.BobAmplitude = 22.f;
        S.BobResponseTime = 0.22f;
        S.MaxRollAngle = 13.f;
        S.LegExtensionRatio = 0.65f;
        S.WalkFrequency = 3.0f;
        S.StrideLength = 90.0f;
        S.StepHeight = 30.0f;
        S.StanceRatio = 0.5f;
        S.BodyWaveCycles = 1.25f;
        S.OrganicStrength = 0.1f;
        S.UpperElevation = 15.f;
        S.MiddleElevation = -10.f;
        S.LowerElevation = -40.f;
        S.TipElevation = -65.f;
        S.BaseSweepAngle = 5.f;
        break;
    case EKMSegmentLegPreset::Crawling:
        S.BobAmplitude = 8.f;
        S.BobResponseTime = 0.13f;
        S.MaxRollAngle = 5.f;
        S.LegExtensionRatio = 0.45f;
        S.WalkFrequency = 3.0f;
        S.StrideLength = 50.0f;
        S.StepHeight = 10.0f;
        S.StanceRatio = 0.5f;
        S.BodyWaveCycles = 1.5f;
        S.OrganicStrength = 0.15f;
        S.UpperElevation = -8.f;
        S.MiddleElevation = -12.f;
        S.LowerElevation = -22.f;
        S.TipElevation = -40.f;
        S.BaseSweepAngle = 18.f;
        break;
    case EKMSegmentLegPreset::Agile:
        S.BobAmplitude = 45.f;
        S.BobResponseTime = 0.30f;
        S.MaxRollAngle = 18.f;
        S.LegExtensionRatio = 0.45f;
        S.WalkFrequency = 4.0f;
        S.StrideLength = 110.0f;
        S.StepHeight = 45.0f;
        S.StanceRatio = 0.5f;
        S.BodyWaveCycles = 2.0f;
        S.OrganicStrength = 0.2f;
        S.UpperElevation = 15.f;
        S.MiddleElevation = -10.f;
        S.LowerElevation = -40.f;
        S.TipElevation = -65.f;
        S.BaseSweepAngle = 3.f;
        break;
    default: break;
    }
    return S;
}

void FKMAnimNode_SegmentLeg::ResolveSettings()
{
    if (!EnableDetailTuning)
    {
        ResolvedSettings = MakePreset(Preset);
    }
    else
    {
        switch (Preset)
        {
        case EKMSegmentLegPreset::Heavy: ResolvedSettings = HeavyDetails; break;
        case EKMSegmentLegPreset::Crawling: ResolvedSettings = CrawlingDetails; break;
        case EKMSegmentLegPreset::Agile: ResolvedSettings = AgileDetails; break;
        default: ResolvedSettings = BalancedDetails; break;
        }
    }
    // V3.25: both runtime and preview consume the same procedural gait clock.
    // Retain old UPROPERTY names for loading existing AnimBPs, not for execution.
    ResolvedSettings.AdaptiveFootRelease = false;
    ResolvedSettings.AdaptiveSwingDuration = false;
    ResolvedSettings.EmergencyRearRelease = false;
    ResolvedSettings.AllowClusterOverlap = false;
    if (Preset == EKMSegmentLegPreset::Heavy)
    {
        const float variation = FMath::Clamp(ResolvedSettings.GaitVariation, 0.f, 1.f);
        ResolvedSettings.HeavyStepVariationStrength *= variation;
        ResolvedSettings.HeavyTimingVariation *= variation;
        ResolvedSettings.SegmentPhaseVariation *= variation;
    }
    else
    {
        // Non-Heavy organic motion uses its original authored variation.
        ResolvedSettings.OrganicStrength *= FMath::Clamp(ResolvedSettings.GaitVariation, 0.f, 1.f);
    }
}

void FKMAnimNode_SegmentLeg::Initialize_AnyThread(const FAnimationInitializeContext& Context)
{
    FAnimNode_SkeletalControlBase::Initialize_AnyThread(Context);
    ResolveSettings();
    ResetSurfaceTraversal();
    bWasSurfaceBodyOnly = false;
    SpineRequests.Reset(); FootRequests.Reset(); SpineGround.Reset(); FootGround.Reset();
    HeightOffsets.Reset(); SpineHeightValid.Reset(); FootHeights.Reset(); FootHeightValid.Reset();
    FootDebugTargets.Reset(); FootDebugActual.Reset(); TraceElapsed = 1.0;
    CachedMoveSpeed = 0.f;
    ReportedMoveSpeed = 0.f;
    MeasuredMoveSpeed = 0.f;
    bHasPreviousOwnerPosition = false;
    bUsingMeasuredSpeed = false;
    DebugRequestedTravel = DebugAppliedTravel = DebugLiftHeight = DebugIKError = 0.0;
    EffectiveMoveSpeed = 0.f;
    FootPlants.Reset(); BodyReactions.Reset(); OrganicSteps.Reset(); RuntimeSteps.Reset();
    NextRestClusterReleaseGroupId = 1;
    DebugRestClusterReleasePending = DebugRestClusterReleased = 0;
    DebugRestClusterPoseHolding = DebugRestClusterPoseReleasing = DebugRestClusterPoseReleased = 0;
    DebugRestEncounterWakes = DebugRestTimeoutWakes = DebugRestHandoffDeferred = 0;
    DebugRestSlipWakes = 0;
    DebugRestSlipMaxRatio = 0.0;
    ParticipationLowSupportTime = 0.0;
    ResetFootprints(); FootprintTime = 0.0;
    WalkPhase = 0.0;
    GaitClock = 0.0;
    WalkWeight = 0.0;
    SmoothedSpeedRatio = 0.0;
    EffectiveWalkFrequency = 0.0;
}

bool FKMAnimNode_SegmentLeg::HasPreUpdate() const
{
    return true;
}


void FKMAnimNode_SegmentLeg::ResetSurfaceTraversal()
{
    SurfaceGuideCS.Reset();
    SurfaceProbes.Reset();
    SurfaceDebugPath.Reset();
    SurfaceTraceElapsed = 1.0;
    bIsSurfacePathApplied = false;
    DebugSurfaceLinkError = DebugSurfaceHeadLift = 0.0;
    DebugSurfaceHits = 0;
}

void FKMAnimNode_SegmentLeg::UpdateSurfaceProfile(const USkeletalMeshComponent* mesh, double deltaTime)
{
    if (bIsSurfaceTraversalEnabled == false || mesh == nullptr || mesh->GetWorld() == nullptr)
    {
        ResetSurfaceTraversal();
        return;
    }
    SurfaceTraceElapsed += FMath::Clamp(deltaTime, 0.0, 0.25);
    const double frequency = FMath::Clamp(static_cast<double>(SurfaceProbeFrequency), 5.0, 60.0);
    if (SurfaceTraceElapsed < 1.0/frequency) return;
    if (SurfaceGuideCS.Num() < 2)
    {
        SurfaceProbes.Reset();
        return;
    }
    SurfaceTraceElapsed = 0.0;
    UWorld* world = mesh->GetWorld();
    const FTransform meshWorld = mesh->GetComponentTransform();
    TArray<FVector> guides;
    for (const FVector& point : SurfaceGuideCS)
    {
        const FVector worldPoint = meshWorld.TransformPosition(point);
        if (worldPoint.ContainsNaN()) { SurfaceProbes.Reset(); return; }
        if (guides.IsEmpty() || FVector::Dist2D(worldPoint, guides.Last()) > UE_SMALL_NUMBER)
            guides.Add(worldPoint);
    }
    if (guides.Num() < 2) { SurfaceProbes.Reset(); return; }
    FVector headForward = guides[0]-guides[1]; headForward.Z = 0.0;
    headForward = headForward.GetSafeNormal();
    FVector tailBack = guides.Last()-guides[guides.Num()-2]; tailBack.Z=0.0;
    tailBack = tailBack.GetSafeNormal();
    const double lookAhead = FMath::Clamp(static_cast<double>(SurfaceLookAhead), 50.0, 2000.0);
    const double requestedSpacing = FMath::Clamp(static_cast<double>(SurfaceProbeSpacing), 5.0, 100.0);
    double longest = 0.0, total = 0.0;
    for (int32 index = 1; index < guides.Num(); ++index)
    {
        longest = FMath::Max(longest,FVector::Dist(guides[index-1],guides[index]));
        total += FVector::Dist2D(guides[index-1],guides[index]);
    }
    // Some tail extension is required by a chord crossing a curved profile.
    const double rearExtension = FMath::Max(longest*2.0, requestedSpacing*3.0);
    TArray<FVector> knots;
    knots.Add(guides[0]+headForward*lookAhead);
    knots.Append(guides);
    knots.Add(guides.Last()+tailBack*rearExtension);
    total += lookAhead+rearExtension;
    const double spacing = FMath::Max(requestedSpacing,
        total/FMath::Max(1, MaxSurfaceBaseProbes-knots.Num()-1));

    FCollisionQueryParams params(SCENE_QUERY_STAT(SegmentSurfaceProfile), false);
    if (mesh->GetOwner() != nullptr) params.AddIgnoredActor(mesh->GetOwner());
    params.AddIgnoredComponent(mesh);
    const double up = FMath::Clamp(static_cast<double>(SurfaceProbeUp),50.0,3000.0);
    const double down = FMath::Clamp(static_cast<double>(SurfaceProbeDown),50.0,3000.0);
    const double normalZ = FMath::Clamp(static_cast<double>(ResolvedSettings.MinGroundNormalZ),0.0,1.0);
    auto Probe = [&](const FVector& guide, double distance)
    {
        FKMSegmentSurfaceProbe sample;
        sample.Guide=guide; sample.GuideDistance=distance;
        FHitResult hit;
        const FVector start=guide+FVector::UpVector*up;
        const FVector end=guide-FVector::UpVector*down;
        if (world->LineTraceSingleByChannel(hit,start,end,ResolvedSettings.GroundTraceChannel,params)
            && hit.bStartPenetrating == false && hit.ImpactNormal.Z >= normalZ)
        {
            sample.bHit=true;
            sample.GroundZ=hit.ImpactPoint.Z;
        }
        return sample;
    };
    TArray<FKMSegmentSurfaceProbe> base;
    double distance=-lookAhead;
    base.Add(Probe(knots[0],distance));
    for (int32 index = 1; index < knots.Num(); ++index)
    {
        const double span=FVector::Dist2D(knots[index-1],knots[index]);
        if (span <= UE_SMALL_NUMBER) continue;
        const int32 divisions=FMath::Max(1,FMath::CeilToInt(span/spacing));
        for (int32 sub=1;sub<=divisions;++sub)
        {
            const double alpha=static_cast<double>(sub)/divisions;
            base.Add(Probe(FMath::Lerp(knots[index-1],knots[index],alpha),distance+span*alpha));
        }
        distance+=span;
    }
    // Refine abrupt vertical steps within the base sampling interval.
    // The two surface samples bracket the edge instead of moving it by
    // a full probe spacing whenever the actor takes another step.
    TArray<FKMSegmentSurfaceProbe> refined;
    int32 refineBudget=MaxSurfaceRefineTraces;
    for (int32 index=0;index<base.Num()-1;++index)
    {
        const FKMSegmentSurfaceProbe& a=base[index];
        const FKMSegmentSurfaceProbe& b=base[index+1];
        refined.Add(a);
        const double span=b.GuideDistance-a.GuideDistance;
        if (a.bHit == false || b.bHit == false
            || FMath::Abs(b.GroundZ-a.GroundZ) <= FMath::Max(25.0,span*0.8)) continue;
        FKMSegmentSurfaceProbe left=a,right=b;
        for (int32 pass=0;pass<5 && refineBudget>0;++pass)
        {
            if (right.GuideDistance-left.GuideDistance <= 1.0) break;
            FKMSegmentSurfaceProbe middle=Probe((left.Guide+right.Guide)*0.5,
                (left.GuideDistance+right.GuideDistance)*0.5);
            --refineBudget;
            if (middle.bHit == false) break;
            if (FMath::Abs(middle.GroundZ-a.GroundZ) <= FMath::Abs(middle.GroundZ-b.GroundZ)) left=middle;
            else right=middle;
        }
        if (left.GuideDistance>a.GuideDistance+UE_SMALL_NUMBER) refined.Add(left);
        if (right.GuideDistance<b.GuideDistance-UE_SMALL_NUMBER
            && right.GuideDistance>left.GuideDistance+UE_SMALL_NUMBER) refined.Add(right);
    }
    if (base.IsEmpty() == false) refined.Add(base.Last());
    // Do not interpolate across unsupported terrain. Retain only the
    // contiguous supported run containing the input head.
    int32 head=INDEX_NONE;
    double best=TNumericLimits<double>::Max();
    for (int32 index=0;index<refined.Num();++index)
    {
        const double error=FMath::Abs(refined[index].GuideDistance);
        if (error<best) { best=error;head=index; }
    }
    SurfaceProbes.Reset();
    DebugSurfaceHits=0;
    if (head==INDEX_NONE || refined[head].bHit==false) return;
    int32 first=head,last=head;
    while (first>0 && refined[first-1].bHit) --first;
    while (last+1<refined.Num() && refined[last+1].bHit) ++last;
    for (int32 index=first;index<=last;++index) SurfaceProbes.Add(refined[index]);
    DebugSurfaceHits=SurfaceProbes.Num();
    if (DrawDebug)
    {
        for (const FKMSegmentSurfaceProbe& sample:SurfaceProbes)
        {
            FVector point=sample.Guide;point.Z=sample.GroundZ;
            DrawDebugPoint(world,point,6.f,FColor::Cyan,false,0.05f);
        }
    }
}

void FKMAnimNode_SegmentLeg::PreUpdate(const UAnimInstance* AnimInstance)
{
    FAnimNode_SkeletalControlBase::PreUpdate(AnimInstance);
    ResolveSettings();
    const USkeletalMeshComponent* Mesh = AnimInstance ? AnimInstance->GetSkelMeshComponent() : nullptr;
    const AActor* Owner = Mesh ? Mesh->GetOwner() : nullptr;
    const FVector Velocity = Owner ? Owner->GetVelocity() : FVector::ZeroVector;
    ReportedMoveSpeed = Velocity.ContainsNaN() ? 0.f : static_cast<float>(Velocity.Size2D());
    CachedMoveSpeed = ReportedMoveSpeed;
    MeasuredMoveSpeed = 0.f;
    bUsingMeasuredSpeed = false;
    UWorld* World = Mesh ? Mesh->GetWorld() : nullptr;
    // Mover-based pawns may not publish a useful APawn velocity. Sample actual
    // owner displacement before trace throttling, never mesh/bone movement.
    if (Owner && World)
    {
        const FVector Position = Owner->GetActorLocation();
        const double Dt = World->GetDeltaSeconds();
        if (bHasPreviousOwnerPosition && !Position.ContainsNaN() && Dt > UE_SMALL_NUMBER && Dt <= 0.25)
        {
            const double Distance = FVector::Dist2D(Position, PreviousOwnerPosition);
            if (Distance <= MaxFallbackDisplacement && Distance / Dt <= MaxFallbackSpeed)
            {
                MeasuredMoveSpeed = static_cast<float>(Distance / Dt);
                if (ReportedMoveSpeed < MinWalkSpeed && MeasuredMoveSpeed >= MinWalkSpeed)
                {
                    CachedMoveSpeed = MeasuredMoveSpeed;
                    bUsingMeasuredSpeed = true;
                }
            }
        }
        PreviousOwnerPosition = Position;
        bHasPreviousOwnerPosition = !Position.ContainsNaN();
    }
    else bHasPreviousOwnerPosition = false;
    UpdateSurfaceProfile(Mesh, World ? static_cast<double>(World->GetDeltaSeconds()) : 0.0);
    if (!World) { SpineGround.Reset(); FootGround.Reset(); FootprintGround.Reset(); return; }
    if (bIsSurfaceTraversalEnabled && DrawDebug)
    {
        for (int32 index=1; index<SurfaceDebugPath.Num(); ++index)
            DrawDebugLine(World, SurfaceDebugPath[index-1], SurfaceDebugPath[index], FColor::Green, false, 0.04f, 0, 2.f);
    }
    TraceElapsed += FMath::Max(0.f, World->GetDeltaSeconds());
    const double TraceHz = FMath::Clamp(static_cast<double>(ResolvedSettings.TerrainTraceFrequency), 1.0, 120.0);
    if (TraceElapsed < 1.0 / TraceHz) return;
    const double SampleDt = FMath::Min(TraceElapsed, 0.25);
    TraceElapsed = 0.0;
    FCollisionQueryParams Params(SCENE_QUERY_STAT(SegmentLegTerrain), false);
    if (Owner) Params.AddIgnoredActor(Owner);
    Params.AddIgnoredComponent(Mesh);
    auto Trace = [&](const TArray<FVector>& Requests, TArray<FGroundSample>& Samples, bool bDraw, bool bHoldMiss)
    {
        Samples.SetNum(Requests.Num());
        for (int32 I = 0; I < Requests.Num(); ++I)
        {
            FGroundSample& Sample = Samples[I];
            FGroundSample Raw; Raw.Request = Requests[I];
            const FVector Start = Requests[I] + FVector::UpVector * FMath::Max(0.f, ResolvedSettings.GroundTraceUp);
            const FVector End = Requests[I] - FVector::UpVector * FMath::Max(0.f, ResolvedSettings.GroundTraceDown);
            FHitResult Hit;
            if (World->LineTraceSingleByChannel(Hit, Start, End, ResolvedSettings.GroundTraceChannel, Params) && Hit.ImpactNormal.Z >= FMath::Clamp(ResolvedSettings.MinGroundNormalZ, 0.f, 1.f))
            { Raw.bHit = true; Raw.Point = Hit.ImpactPoint; Raw.Normal = Hit.ImpactNormal; }
            if (!Sample.bHit) Sample = Raw;
            else if (!Raw.bHit)
            {
                Sample.PendingTime = 0.0;
                Sample.MissTime += SampleDt;
                if (bHoldMiss == false || Sample.MissTime > FMath::Max(0.f, GroundMissHoldTime)) Sample = Raw;
            }
            else
            {
                Sample.MissTime = 0.0;
                const double DZ = Raw.Point.Z - Sample.Point.Z;
                const double Dead = FMath::Max(0.f, GroundHeightDeadZone);
                const double Threshold = FMath::Max(Dead, static_cast<double>(GroundHysteresis));
                if (FMath::Abs(DZ) <= Dead)
                {
                    Sample.Request = Raw.Request;
                    Sample.Point.X = Raw.Point.X; Sample.Point.Y = Raw.Point.Y;
                    Sample.PendingTime = 0.0;
                }
                else if (FMath::Abs(DZ) <= Threshold || GroundSwitchConfirmTime <= 0.f) Sample = Raw;
                else
                {
                    if (Sample.PendingTime <= 0.0 || FMath::Abs(Raw.Point.Z-Sample.PendingZ) > Threshold)
                    { Sample.PendingZ = Raw.Point.Z; Sample.PendingTime = SampleDt; }
                    else Sample.PendingTime += SampleDt;
                    if (Sample.PendingTime >= GroundSwitchConfirmTime) Sample = Raw;
                }
            }
            if (bDraw) DrawDebugLine(World, Start, Sample.bHit ? Sample.Point : End, Sample.bHit ? FColor::Green : FColor::Red, false, 0.04f);
        }
    };
    if (ResolvedSettings.EnableSpineGroundAdaptation) Trace(SpineRequests, SpineGround, DrawDebug, true); else SpineGround.Reset();
    if (ResolvedSettings.EnableFootGroundIK) Trace(FootRequests, FootGround, DrawDebug, false); else FootGround.Reset();
    // Legacy footprint probes remain disabled by ResolveSettings in V3.25.
    if (IsSharedFootprintsEnabled() == true)
    {
        FootprintGround.Init(FGroundSample(), FootprintTracks.Num());
        for (int32 index = 0; index < FootprintTracks.Num(); ++index)
        {
            const FFootprintTrack& track = FootprintTracks[index];
            if (track.bHasPlan == false || track.bIsPlanRejected == true)
            {
                continue;
            }
            FGroundSample& sample = FootprintGround[index];
            sample.Request = track.Plan.Point;
            const FVector start = sample.Request + FVector::UpVector*FMath::Max(0.f, ResolvedSettings.GroundTraceUp);
            const FVector end = sample.Request - FVector::UpVector*FMath::Max(0.f, ResolvedSettings.GroundTraceDown);
            FHitResult hit;
            if (World->LineTraceSingleByChannel(hit, start, end, ResolvedSettings.GroundTraceChannel, Params)
                && hit.ImpactNormal.Z >= FMath::Clamp(ResolvedSettings.MinGroundNormalZ, 0.f, 1.f))
            {
                sample.bHit = true;
                sample.Point = hit.ImpactPoint;
                sample.Normal = hit.ImpactNormal;
            }
            if (DrawDebug == true)
            {
                DrawDebugPoint(World, sample.Request, 10.f, sample.bHit ? FColor::Magenta : FColor::Red, false, 0.04f);
            }
        }
    }
    else
    {
        FootprintGround.Reset();
    }
    for (int32 I = 0; I < FootDebugTargets.Num(); ++I)
    {
        if (DrawDebug) DrawDebugPoint(World, FootDebugTargets[I], 8.f, FColor::Cyan, false, 0.04f);
        if (DrawDebug && FootDebugActual.IsValidIndex(I)) DrawDebugLine(World, FootDebugActual[I], FootDebugTargets[I], FColor::Yellow, false, 0.04f);
    }
}

void FKMAnimNode_SegmentLeg::UpdateInternal(const FAnimationUpdateContext& Context)
{
    FAnimNode_SkeletalControlBase::UpdateInternal(Context);
    ResolveSettings();
    const double Dt = FMath::Clamp(static_cast<double>(Context.GetDeltaTime()), 0.0, 0.25);
    TerrainDt = Dt;
    FootprintTime += Dt;
    EffectiveMoveSpeed = EnableTestWalking && FMath::IsFinite(TestVelocity) ? FMath::Max(0.f, TestVelocity) : CachedMoveSpeed;
    const bool bMoving = ResolvedSettings.EnableWalking && EffectiveMoveSpeed >= FMath::Max(0.f, MinWalkSpeed)
        && EffectiveMoveSpeed > UE_SMALL_NUMBER;
    const double SpeedRatio = bMoving ? FMath::Clamp(static_cast<double>(EffectiveMoveSpeed) /
        FMath::Max(1.f, ResolvedSettings.ReferenceMoveSpeed), 0.0, 3.0) : 0.0;
    const double Blend = WalkBlendSpeed > 0.f ? 1.0 - FMath::Exp(-static_cast<double>(WalkBlendSpeed) * Dt) : 1.0;
    // Speed controls cadence; weight is only a start/stop envelope.
    WalkWeight = FMath::Lerp(WalkWeight, bMoving ? 1.0 : 0.0, Blend);
    SmoothedSpeedRatio = FMath::Lerp(SmoothedSpeedRatio, SpeedRatio, Blend);
    if (WalkWeight < 0.001 && !bMoving)
    {
        WalkWeight = 0.0;
        SmoothedSpeedRatio = 0.0;
    }
    double GaitAdvance = 0.0;
    const double maxFrequency = FMath::Clamp(static_cast<double>(ResolvedSettings.MaxWalkFrequency), 0.1, 20.0);
    EffectiveWalkFrequency = FMath::Clamp(
        static_cast<double>(ResolvedSettings.WalkFrequency) * SmoothedSpeedRatio, 0.0, maxFrequency);
    if (EnableTestWalking && FreezeWalkingPhase)
    {
        WalkPhase = FMath::Fmod(FMath::Clamp(static_cast<double>(TestWalkingPhase), 0.0, 1.0), 1.0);
        GaitClock = FMath::Clamp(static_cast<double>(TestWalkingPhase), 0.0, 1.0);
        WalkWeight = bMoving ? 1.0 : 0.0;
        SmoothedSpeedRatio = SpeedRatio;
        EffectiveWalkFrequency = 0.0; // explicit phase scrub; no time advance
    }
    else
    {
        GaitAdvance = Dt * EffectiveWalkFrequency;
        GaitClock += GaitAdvance;
        WalkPhase = WrapLegPhase(GaitClock);
    }
    UpdateOrganicSteps(GaitAdvance, EnableTestWalking && FreezeWalkingPhase);
}

void FKMAnimNode_SegmentLeg::SampleOrganicStep(FOrganicStep& Step, int32 Index) const
{
    const FKMSegmentLegRuntime& Leg = Legs[Index];
    // Per-leg, per-step deterministic hash. No global RNG or per-frame noise.
    uint32 State = uint32(Leg.PairIndex)*747796405u + (Leg.bLeft ? 2891336453u : 277803737u) + Step.Serial*1597334677u;
    auto Random = [&]() { State ^= State << 13; State ^= State >> 17; State ^= State << 5; return double(State & 0x00ffffffu)/16777215.0; };
    const double Organic = FMath::Clamp(GetOrganicStrength(ResolvedSettings)*3.0, 0.0, 1.0);
    const bool bPredator = Preset == EKMSegmentLegPreset::Agile;
    // Shape variation must never alter the shared cadence or swing duration.
    Step.Swing = GetSwingFraction(ResolvedSettings);
    if (Preset == EKMSegmentLegPreset::Heavy)
    {
        // Independent shape-only variation. Do not alter phase, cadence,
        // swing duration, ground contact, or the FootPlant world anchor.
        const double strength = FMath::Clamp(static_cast<double>(ResolvedSettings.HeavyStepVariationStrength), 0.0, 1.0);
        const double mode = Random();
        const double heightSample = Random();
        const double height = mode < 0.25 ? FMath::Lerp(0.80, 0.95, heightSample)
            : mode < 0.90 ? FMath::Lerp(0.95, 1.30, heightSample)
            : FMath::Lerp(1.40, 1.60, heightSample);
        Step.Stride = FMath::Lerp(1.0, FMath::Lerp(0.85, 1.15, Random()), strength);
        Step.Height = FMath::Lerp(1.0, height, strength);
        Step.Bend = FMath::Lerp(1.0, FMath::Lerp(0.90, 1.15, Random()), strength);
        Step.Inward = FMath::Lerp(0.026, FMath::Lerp(0.015, 0.045, Random()), strength);
        return;
    }
    // Keep the original random sequence for the remaining style channels.
    Random();
    Random();
    Step.Stride = 1.0+(Random()-0.5)*0.40*Organic;
    Step.Height = 1.0+(Random()-0.5)*0.40*Organic;
    const double Mode = Random();
    const double Fold = Mode < 0.20 ? -0.10 : Mode < 0.55 ? 0.06 : Mode < 0.85 ? 0.20 : 0.30;
    Step.Inward = FMath::Lerp(0.04, Fold, Organic)*(bPredator ? 1.0 : 0.65);
    Step.Bend = 1.0+(Random()-0.5)*0.50*Organic;
}

bool FKMAnimNode_SegmentLeg::IsHeavyCoordinatedTiming() const
{
    return Preset == EKMSegmentLegPreset::Heavy
        && ResolvedSettings.HeavyCoordinatedTiming == true;
}

double FKMAnimNode_SegmentLeg::GetHeavyStanceGoal() const
{
    const double walk = FMath::Clamp(static_cast<double>(ResolvedSettings.HeavyWalkStanceRatio), 0.10, 0.60);
    // Fast duty tracks the authored walk duty. The old fast-stance field
    // remains an advanced calibration (0.25 at the original 0.42 walk duty).
    const double fast = FMath::Clamp(walk*static_cast<double>(ResolvedSettings.HeavyFastStanceRatio)/0.42, 0.10, walk);
    // At low speed slightly increase support. At reference speed use walk,
    // then reduce support until twice reference speed. No speed-dependent
    // retiming of a stance that has already begun.
    const double slow = FMath::Min(0.60, walk + 0.12);
    return SmoothedSpeedRatio < 1.0
        ? FMath::Lerp(slow, walk, FMath::Clamp(SmoothedSpeedRatio, 0.0, 1.0))
        : FMath::Lerp(walk, fast, FMath::Clamp(SmoothedSpeedRatio - 1.0, 0.0, 1.0));
}

void FKMAnimNode_SegmentLeg::UpdateHeavyCoordinatedStep(FOrganicStep& step, int32 index, bool bResample) const
{
    const FKMSegmentLegRuntime& leg = Legs[index];
    const double strength = FMath::Clamp(static_cast<double>(ResolvedSettings.HeavyTimingVariation), 0.0, 1.0);
    const double direction = ResolvedSettings.HeavyTailToHeadWave == true ? 1.0 : -1.0;
    const double waves = FMath::Clamp(static_cast<double>(ResolvedSettings.BodyWaveCycles), 0.1, 6.0);
    const double segmentOffset = ResolvedSettings.EnableAlternatingSegmentGait
        ? static_cast<double>(leg.PairIndex - 1)*FMath::Clamp(static_cast<double>(ResolvedSettings.SegmentPhaseOffset), 0.0, 1.0)
            + 0.5*FMath::Clamp(static_cast<double>(ResolvedSettings.SegmentPhaseVariation), 0.0, 0.20)
                *HeavyCycleNoise(leg.PairIndex, 0u, 31u)
        : leg.BodyDistanceAlpha*waves;
    const double clock = GaitClock + direction*segmentOffset + (leg.bLeft ? 0.0 : 0.5);

    // Locate the actual cycle between two deterministic jittered boundaries.
    // Consecutive boundaries differ by 0.918-1.082 master cycles at full
    // strength; phase never drifts from the wave or snaps at a boundary.
    int32 cycle = FMath::FloorToInt(clock);
    if (clock < HeavyCycleBoundary(leg, cycle, strength))
    {
        --cycle;
    }
    else if (clock >= HeavyCycleBoundary(leg, cycle + 1, strength))
    {
        ++cycle;
    }
    const double start = HeavyCycleBoundary(leg, cycle, strength);
    const double end = HeavyCycleBoundary(leg, cycle + 1, strength);
    const uint32 serial = static_cast<uint32>(cycle);
    if (bResample == true || step.Serial != serial)
    {
        // Preserve the exact last endpoint during normal stepping, even if
        // a shape setting was edited. Reconstruct it after skips or scrubs.
        if (bResample == true || step.Serial + 1u != serial)
        {
            step.Serial = serial - 1u;
            SampleOrganicStep(step, index);
        }
        step.PreviousStride = step.Stride;
        step.Serial = serial;
        SampleOrganicStep(step, index);
        const double variation = 1.0 + 0.20*strength*HeavyCycleNoise(leg.PairIndex, serial, leg.bLeft ? 4u : 5u);
        const double stance = FMath::Clamp(GetHeavyStanceGoal()*variation, 0.10, 0.65);
        step.Swing = 1.0 - stance;
        // Long swing already gives sparse ground contacts. No forced apex pause.
        step.HoverFraction = 0.0;
    }
    step.Phase = FMath::Clamp((clock - start)/(end - start), 0.0, 1.0 - 1.e-12);
    step.Rate = 1.0/(end - start);
    step.PhaseBias = start - static_cast<double>(cycle);
}

bool FKMAnimNode_SegmentLeg::IsHeavyIndependentTiming() const
{
    return Preset == EKMSegmentLegPreset::Heavy
        && IsHeavyCoordinatedTiming() == false
        && ResolvedSettings.HeavyIndependentTiming == true
        && ResolvedSettings.HeavyTimingVariation > 0.f;
}

void FKMAnimNode_SegmentLeg::SampleHeavyTiming(FOrganicStep& step, int32 index) const
{
    const FKMSegmentLegRuntime& leg = Legs[index];
    const double strength = FMath::Clamp(static_cast<double>(ResolvedSettings.HeavyTimingVariation), 0.0, 1.0);
    // Separate deterministic random stream from the V3.12 shape sampler.
    uint32 state = static_cast<uint32>(leg.PairIndex)*0x9e3779b9u
        + (leg.bLeft ? 0x85ebca6bu : 0xc2b2ae35u) + step.Serial*0x27d4eb2du;
    auto Random = [&state]()
    {
        state += 0x9e3779b9u;
        uint32 value = state;
        value = (value ^ (value >> 16))*0x85ebca6bu;
        value = (value ^ (value >> 13))*0xc2b2ae35u;
        value ^= value >> 16;
        return static_cast<double>(value & 0x00ffffffu) / 16777216.0;
    };
    // Sample duration (not frequency) symmetrically around one master cycle.
    // Fast and slow steps are independently chosen for each leg on each cycle.
    const double duration = FMath::Lerp(1.0, FMath::Lerp(0.68, 1.32, Random()), strength);
    step.Rate = 1.0 / duration;
    step.PhaseBias = FMath::Lerp(-0.24, 0.24, Random()) * strength;
    const bool bHover = Random() < 0.18;
    const double swing = bHover ? FMath::Lerp(0.68, 0.76, Random())
        : FMath::Lerp(0.40, 0.66, Random());
    step.Swing = FMath::Lerp(GetSwingFraction(ResolvedSettings), swing, strength);
    step.HoverFraction = bHover ? FMath::Lerp(0.18, 0.28, Random()) * strength : 0.0;
    step.ReleaseHold = 0.0;
}

void FKMAnimNode_SegmentLeg::AdvanceHeavyTiming(double advance)
{
    if (advance <= 0.0 || OrganicSteps.IsEmpty() == true)
    {
        return;
    }
    const double strength = FMath::Clamp(static_cast<double>(ResolvedSettings.HeavyTimingVariation), 0.0, 1.0);
    const double coupling = FMath::Clamp(static_cast<double>(ResolvedSettings.HeavyPhaseCoupling), 0.0, 1.0);
    // Small master-cycle substeps keep boundary-crossing and support decisions
    // stable even at relatively low frame rates. No per-frame random sampling.
    const int32 substeps = FMath::Max(1, FMath::CeilToInt(advance / 0.025));
    const double delta = advance / static_cast<double>(substeps);
    TArray<uint8, TInlineAllocator<128>> swinging;
    swinging.SetNumUninitialized(OrganicSteps.Num());
    for (int32 substep = 0; substep < substeps; ++substep)
    {
        const double master = WrapLegPhase(WalkPhase - advance + (substep + 0.5)*delta);
        for (int32 index = 0; index < OrganicSteps.Num(); ++index)
        {
            swinging[index] = OrganicSteps[index].Phase < OrganicSteps[index].Swing ? 1 : 0;
        }
        for (int32 index = 0; index < OrganicSteps.Num(); ++index)
        {
            FOrganicStep& step = OrganicSteps[index];
            const FKMSegmentLegRuntime& leg = Legs[index];
            const double nominal = GetLegPhase(leg, ResolvedSettings, master);
            const double error = WrapLegPhase(nominal + step.PhaseBias - step.Phase + 0.5) - 0.5;
            const double rate = FMath::Clamp(step.Rate + 2.0*coupling*error, 0.50, 1.75);
            const double next = step.Phase + delta*rate;
            if (next < 1.0)
            {
                step.Phase = next;
                continue;
            }
            // Soft local support guard: allow both sides to swing, but briefly
            // defer a release if every existing nearby leg is already swinging.
            // The wait is bounded in travel cycles, so a leg cannot deadlock.
            bool bHasNeighbor = false;
            bool bHasSupport = false;
            const int32 neighbors[3] = {leg.Opposite, leg.Neighbors[0], leg.Neighbors[1]};
            for (const int32 neighbor : neighbors)
            {
                if (swinging.IsValidIndex(neighbor) == true)
                {
                    bHasNeighbor = true;
                    bHasSupport |= swinging[neighbor] == 0;
                }
            }
            const double timeToBoundary = (1.0 - step.Phase) / rate;
            const double remaining = FMath::Max(0.0, delta - timeToBoundary);
            const double holdAvailable = FMath::Max(0.0, 0.10*strength - step.ReleaseHold);
            const double hold = bHasNeighbor == true && bHasSupport == false
                ? FMath::Min(remaining, holdAvailable) : 0.0;
            if (hold > 0.0 && hold >= remaining)
            {
                step.ReleaseHold += hold;
                step.Phase = 1.0 - 1.e-12;
                continue;
            }
            // At this boundary only: advance the seed and preserve the old
            // rear endpoint for the next swing. Apply the remaining time
            // using the new step's rate, never snap to the nominal phase.
            step.PreviousStride = step.Stride;
            ++step.Serial;
            SampleOrganicStep(step, index);
            SampleHeavyTiming(step, index);
            step.Phase = (remaining - hold)*step.Rate;
        }
    }
}

void FKMAnimNode_SegmentLeg::UpdateOrganicSteps(double advance, bool bFreeze)
{
    const bool bIndependent = IsHeavyIndependentTiming();
    const bool bCoordinated = IsHeavyCoordinatedTiming();
    const bool bReset = OrganicSteps.Num() != Legs.Num() || OrganicPreset != Preset
        || bOrganicPreview != EnableTestWalking || bOrganicFrozen != bFreeze
        || bIsOrganicIndependent != bIndependent || bIsOrganicCoordinated != bCoordinated;
    if (bReset)
    {
        const bool bTimingChanged = bIsOrganicIndependent != bIndependent || bIsOrganicCoordinated != bCoordinated;
        OrganicSteps.Init(FOrganicStep(), Legs.Num());
        OrganicPreset = Preset;
        bOrganicPreview = EnableTestWalking;
        bOrganicFrozen = bFreeze;
        bIsOrganicIndependent = bIndependent;
        bIsOrganicCoordinated = bCoordinated;
        if (bTimingChanged == true || bIndependent == true || bCoordinated == true)
        {
            ResetFootprints();
            // The existing world-space anchors belong to the previous phase
            // mode. Reacquire them once rather than inheriting stale contacts.
            for (FFootPlantState& plant : FootPlants)
            {
                plant.bValid = false;
                plant.bIsAnchorLocked = false;
                plant.bIsLockReleaseActive = false;
                plant.bIsLanding = false;
                plant.bHasSwingPlan = false;
                plant.bHasSwingGround = false;
                plant.bAdaptiveCycle = false;
                plant.bIsClusterHolding = false;
                plant.bIsParticipationResting = false;
                plant.bIsParticipationWaking = false;
                plant.bIsRestHandoffWake = false;
                plant.bHasEncounterSample = false;
                plant.bHasPreviousActualFoot = false;
                plant.bParticipationWakePending = false;
                plant.bParticipationStartValid = false;
                plant.RestClusterOffsetBodyLocal = FVector::ZeroVector;
                plant.ResetRestSlip();
                plant.ResetRestClusterRelease();
                plant.ParticipationAge = 0.0;
                plant.bParticipationHasNominalPhase = false;
                plant.bParticipationWasNominalSwing = false;
                plant.bCatchUpCycleValid = false;
                plant.SwingCatchUpFactor = 1.0;
                plant.bHasPreviousHip = false;
                plant.StanceElapsed = 0.0;
                plant.bNeedsReplant = true;
                plant.AnchorMissTime = 0.0;
            }
        }
    }
    if (bIndependent == true && bReset == false && bFreeze == false)
    {
        AdvanceHeavyTiming(advance);
    }

    for (int32 index = 0; index < OrganicSteps.Num(); ++index)
    {
        FOrganicStep& step = OrganicSteps[index];
        const FKMSegmentLegRuntime& leg = Legs[index];
        const double nominal = GetLegPhase(leg, ResolvedSettings, WalkPhase);
        if (bCoordinated == true)
        {
            UpdateHeavyCoordinatedStep(step, index, bReset || bFreeze);
        }
        else if (bReset || bFreeze)
        {
            step.Serial = 0;
            SampleOrganicStep(step, index);
            step.PreviousStride = step.Stride;
            if (bIndependent == true)
            {
                SampleHeavyTiming(step, index);
                step.Phase = WrapLegPhase(nominal + step.PhaseBias);
            }
        }
        else if (bIndependent == false)
        {
            // Count cycle crossings only for the style seed. All legs derive
            // their actual phase from the master clock, never from this count.
            // The difference between the unwrapped advance and the actual
            // wrapped nominal phase equals the number of completed cycles.
            // Rounding here avoids missing the swing boundary at float precision.
            const int32 crossed = FMath::Max(0, FMath::RoundToInt(step.Phase + advance - nominal));
            if (crossed > 0)
            {
                // Handle skipped frames: sample the immediately preceding
                // cycle, then the new cycle, rather than an old stride.
                if (crossed > 1)
                {
                    step.Serial += static_cast<uint32>(crossed - 1);
                    SampleOrganicStep(step, index);
                }
                step.PreviousStride = step.Stride;
                ++step.Serial;
                SampleOrganicStep(step, index);
            }
            else if (Preset != EKMSegmentLegPreset::Heavy)
            {
                // Maintain existing live style-control behavior for other presets.
                SampleOrganicStep(step, index);
            }
        }

        if (bIndependent == false && bCoordinated == false)
        {
            step.Phase = nominal;
            step.Swing = GetSwingFraction(ResolvedSettings);
        }
        if (step.Phase < step.Swing)
        {
            const double t = GetSwingProgress(step.Phase / step.Swing, step.HoverFraction);
            step.Stage = t < 0.18 ? EStepStage::Release : t < 0.45 ? EStepStage::Fold
                : t < 0.85 ? EStepStage::Reach : EStepStage::Plant;
        }
        else
        {
            step.Stage = (step.Phase - step.Swing) / (1.0 - step.Swing) < 0.25
                ? EStepStage::Load : EStepStage::Push;
        }
    }
}

FTransform FKMAnimNode_SegmentLeg::ReferenceComponentTransform(FCompactPoseBoneIndex Index, const FBoneContainer& RequiredBones) const
{
    FTransform Result = RequiredBones.GetRefPoseTransform(Index);
    for (FCompactPoseBoneIndex Parent = RequiredBones.GetParentBoneIndex(Index);
         Parent.GetInt() != INDEX_NONE; Parent = RequiredBones.GetParentBoneIndex(Parent))
    {
        Result = Result * RequiredBones.GetRefPoseTransform(Parent);
    }
    return Result;
}

bool FKMAnimNode_SegmentLeg::BuildLeg(int32 PairIndex, bool bLeft, const FBoneContainer& RequiredBones, FKMSegmentLegRuntime& Leg) const
{
    Leg.PairIndex = PairIndex;
    Leg.bLeft = bLeft;
    const TCHAR* Side = bLeft ? TEXT("l") : TEXT("r");
    const int32 jointCount = FMath::Clamp(LegJointCount, 2, 8);
    for (int32 Joint = 0; Joint <= jointCount; ++Joint)
    {
        FBoneReference Ref;
        const FString Name = Joint == 0
            ? FString::Printf(TEXT("leg_%02d_root_%s"), PairIndex, Side)
            : FString::Printf(TEXT("leg_%02d_%02d_%s"), PairIndex, Joint, Side);
        Ref.BoneName = FName(*Name);
        Ref.Initialize(RequiredBones);
        if (!Ref.IsValidToEvaluate(RequiredBones))
        {
            return false;
        }
        const FCompactPoseBoneIndex Index = Ref.GetCompactPoseIndex(RequiredBones);
        if (Joint > 0 && RequiredBones.GetParentBoneIndex(Index) != Leg.Bones.Last())
        {
            return false;
        }
        Leg.Bones.Add(Index);
    }
    Leg.Body = RequiredBones.GetParentBoneIndex(Leg.Bones[0]);
    if (Leg.Body.GetInt() == INDEX_NONE)
    {
        return false;
    }

    const FTransform BodyRef = ReferenceComponentTransform(Leg.Body, RequiredBones);
    TArray<FTransform, TInlineAllocator<9>> RefCS;
    RefCS.SetNum(jointCount + 1);
    Leg.ReferenceHandedness.SetNum(jointCount + 1);
    for (int32 Joint = 0; Joint <= jointCount; ++Joint)
    {
        RefCS[Joint] = ReferenceComponentTransform(Leg.Bones[Joint], RequiredBones);
    }
    Leg.ReferenceHandedness[0] = ScaleHandedness(RefCS[0].GetScale3D());
    FVector Up = ReferenceUp.GetSafeNormal();
    if (Up.IsNearlyZero() || Up.ContainsNaN())
    {
        Up = FVector::UpVector;
    }
    Leg.UpBodyLocal = BodyRef.InverseTransformVectorNoScale(Up).GetSafeNormal();
    Leg.RefHip = RefCS[1].GetTranslation();
    const FVector Outward = SafePlaneDirection(RefCS[jointCount].GetTranslation() - RefCS[1].GetTranslation(), Up,
        RefCS[1].GetTranslation() - BodyRef.GetTranslation());
    if (Outward.IsNearlyZero())
    {
        return false;
    }

    for (int32 Joint = 1; Joint <= jointCount; ++Joint)
    {
        // Terminal bone may have no tip child. Infer its axis from the preceding segment.
        const FVector Segment = Joint < jointCount
            ? RefCS[Joint + 1].GetTranslation() - RefCS[Joint].GetTranslation()
            : RefCS[jointCount].GetTranslation() - RefCS[jointCount - 1].GetTranslation();
        if (Segment.IsNearlyZero())
        {
            return false;
        }
        const FVector Planar = SafePlaneDirection(Segment, Up, Outward);
        Leg.PlanarDirectionsBodyLocal.Add(BodyRef.InverseTransformVectorNoScale(Planar).GetSafeNormal());
        Leg.ReferenceHandedness[Joint] = ScaleHandedness(RefCS[Joint].GetScale3D());
        if (Joint == jointCount)
        {
            Leg.TerminalAxisLocal = RefCS[jointCount].InverseTransformVectorNoScale(Segment).GetSafeNormal();
        }
    }
    return true;
}

void FKMAnimNode_SegmentLeg::InitializeBoneReferences(const FBoneContainer& RequiredBones)
{
    Legs.Reset();
    const int32 Count = FMath::Clamp(LegPairCount, 1, 64);
    Legs.Reserve(Count * 2);
    for (int32 Pair = 1; Pair <= Count; ++Pair)
    {
        for (int32 Side = 0; Side < 2; ++Side)
        {
            FKMSegmentLegRuntime Leg;
            if (BuildLeg(Pair, Side == 0, RequiredBones, Leg))
            {
                Legs.Add(MoveTemp(Leg));
            }
        }
    }
    // Accumulate actual reference spine distances between successive leg-bearing
    // body bones, following their ancestor chain (including intermediate bones).
    TArray<FCompactPoseBoneIndex> Bodies;
    TArray<double> Distances;
    double Total = 0.0;
    for (const FKMSegmentLegRuntime& Leg : Legs)
    {
        if (Bodies.Contains(Leg.Body)) continue;
        if (!Bodies.IsEmpty())
        {
            const FCompactPoseBoneIndex Previous = Bodies.Last();
            FCompactPoseBoneIndex Child = Leg.Body;
            double Arc = 0.0;
            while (Child.GetInt() != INDEX_NONE && Child != Previous)
            {
                const FCompactPoseBoneIndex Parent = RequiredBones.GetParentBoneIndex(Child);
                if (Parent.GetInt() == INDEX_NONE) break;
                Arc += FVector::Dist(ReferenceComponentTransform(Child, RequiredBones).GetTranslation(),
                    ReferenceComponentTransform(Parent, RequiredBones).GetTranslation());
                Child = Parent;
            }
            Total += Child == Previous ? Arc : FVector::Dist(
                ReferenceComponentTransform(Leg.Body, RequiredBones).GetTranslation(),
                ReferenceComponentTransform(Previous, RequiredBones).GetTranslation());
        }
        Bodies.Add(Leg.Body);
        Distances.Add(Total);
    }
    for (FKMSegmentLegRuntime& Leg : Legs)
    {
        const int32 BodyIndex = Bodies.IndexOfByKey(Leg.Body);
        Leg.BodyDistanceAlpha = Total > UE_SMALL_NUMBER && Distances.IsValidIndex(BodyIndex)
            ? Distances[BodyIndex] / Total : 0.0;
    }
    // Only immediately adjacent legs on the same side are compared.
    for (int32 I = 0; I < Legs.Num(); ++I)
    {
        FKMSegmentLegRuntime& Leg = Legs[I];
        Leg.Opposite = Legs.IndexOfByPredicate([&](const FKMSegmentLegRuntime& other)
        {
            return other.PairIndex == Leg.PairIndex && other.bLeft != Leg.bLeft;
        });
        for (int32 Slot = 0; Slot < 2; ++Slot)
        {
            const int32 NeighborPair = Leg.PairIndex + (Slot == 0 ? -1 : 1);
            const int32 J = Legs.IndexOfByPredicate([&](const FKMSegmentLegRuntime& Other)
            {
                return Other.bLeft == Leg.bLeft && Other.PairIndex == NeighborPair;
            });
            if (J != INDEX_NONE)
            {
                Leg.Neighbors[Slot] = J;
                Leg.RefGap[Slot] = FVector::Dist(Leg.RefHip, Legs[J].RefHip);
            }
        }
    }
    TerrainBones.Reset();
    // Explicit head-to-tail chain, excluding actor root and jaw/leg branches.
    for (int32 I = -1; I <= FMath::Clamp(LegPairCount, 1, 64); ++I)
    {
        FBoneReference Ref;
        Ref.BoneName = I == -1 ? FName(TEXT("head")) : I == 0 ? FName(TEXT("neck")) : FName(*FString::Printf(TEXT("spine_%02d"), I));
        Ref.Initialize(RequiredBones);
        if (!Ref.IsValidToEvaluate(RequiredBones)) break;
        const auto Bone = Ref.GetCompactPoseIndex(RequiredBones);
        if (!TerrainBones.IsEmpty() && RequiredBones.GetParentBoneIndex(Bone) != TerrainBones.Last()) break;
        TerrainBones.Add(Bone);
    }
    ResetSurfaceTraversal();
    bWasSurfaceBodyOnly = false;
    HeightOffsets.Init(0.0, TerrainBones.Num());
    SpineHeightValid.Init(0, TerrainBones.Num());
    FootHeights.Init(0.0, Legs.Num()); FootHeightValid.Init(0, Legs.Num());
    SpineRequests.Reset(); FootRequests.Reset(); SpineGround.Reset(); FootGround.Reset();
    FootPlants.Reset();
    ResetFootprints();
    OrganicSteps.Reset();
    HipPositions.SetNum(Legs.Num());
    BodyPositions.SetNum(Legs.Num());
}

bool FKMAnimNode_SegmentLeg::IsValidToEvaluate(const USkeleton* Skeleton, const FBoneContainer& RequiredBones)
{
    return !Legs.IsEmpty();
}

bool FKMAnimNode_SegmentLeg::HasGround(const TArray<FGroundSample>& Samples, int32 Index, const FVector& Request) const
{
    const double MaxSampleError = FMath::Max(0.f, ResolvedSettings.GroundSampleMaxXYError);
    return Samples.IsValidIndex(Index) && Samples[Index].bHit &&
        (MaxSampleError <= 0.0 || FVector::DistSquared2D(Samples[Index].Request, Request) <= FMath::Square(MaxSampleError));
}

void FKMAnimNode_SegmentLeg::EvaluateSkeletalControl_AnyThread(FComponentSpacePoseContext& Output, TArray<FBoneTransform>& OutBoneTransforms)
{
    const FTransform MeshWorld = Output.AnimInstanceProxy->GetComponentTransform();
    // Build a root-only scale pass. The engine propagates it through local pose
    // hierarchy; the solver consumes the resulting already-scaled pose.
    TArray<FBoneTransform> RootTransforms;
    const double Scale = SafeLegScale(ResolvedSettings.LegLengthScale);
    RootTransforms.Reserve(Legs.Num());
    for (const FKMSegmentLegRuntime& Leg : Legs)
    {
        FTransform Root = Output.Pose.GetComponentSpaceTransform(Leg.Bones[0]);
        Root.SetScale3D(Root.GetScale3D() * Scale);
        RootTransforms.Emplace(Leg.Bones[0], Root);
    }
    RootTransforms.Sort(FCompareBoneTransformIndex());
    if (RootScaleOnly)
    {
        ResetSurfaceTraversal();
        bWasSurfaceBodyOnly = false;
        SpineRequests.Reset(); FootRequests.Reset();
        FootDebugTargets.Reset(); FootDebugActual.Reset();
        SpineHeightValid.Reset(); FootHeightValid.Reset(); FootPlants.Reset(); BodyReactions.Reset(); OrganicSteps.Reset(); RuntimeSteps.Reset();
        ResetFootprints();
        ValidSpineHits = ValidFootHits = 0;
        DebugGroundIKFeet = 0;
        DebugGroundIKAlpha = 0.0;
        DebugPlantedFeet = 0; DebugFootLockReleased = 0; DebugFootLockError = 0.0;
        OutBoneTransforms.Append(RootTransforms);
        return;
    }
    // Work on a copy: base skeletal control still owns final Alpha blending.
    FComponentSpacePoseContext ScaledOutput(Output.AnimInstanceProxy);
    ScaledOutput.Pose = Output.Pose;
    if (!FMath::IsNearlyEqual(Scale, 1.0))
    {
        ScaledOutput.Pose.LocalBlendCSBoneTransforms(RootTransforms, 1.f);
    }
    TArray<FTransform> OriginalBody, AdjustedBody;
    const bool bBodyOnly = bIsSurfaceTraversalEnabled && bIsSurfaceBodyOnly;
    if (bBodyOnly != bWasSurfaceBodyOnly)
    {
        // Never reuse contacts captured before a body-only preview.
        FootPlants.Reset(); BodyReactions.Reset();
        FootHeightValid.Reset(); FootHeights.Reset();
        FootRequests.Reset(); FootGround.Reset();
        ResetFootprints();
        bWasSurfaceBodyOnly=bBodyOnly;
    }
    SolveBody(ScaledOutput, MeshWorld, OriginalBody, AdjustedBody, OutBoneTransforms);
    if (bBodyOnly == true)
    {
        // Child pose inherits the moved body. Keep the explicit leg scale
        // by transporting each already-scaled root to its adjusted parent.
        for (int32 index=0; index<Legs.Num(); ++index)
        {
            const FKMSegmentLegRuntime& leg=Legs[index];
            FTransform root=ScaledOutput.Pose.GetComponentSpaceTransform(leg.Bones[0]);
            const int32 body=TerrainBones.IndexOfByKey(leg.Body);
            if (OriginalBody.IsValidIndex(body) && AdjustedBody.IsValidIndex(body))
            {
                const FTransform& before=OriginalBody[body];
                const FTransform& after=AdjustedBody[body];
                const FQuat delta=(after.GetRotation()*before.GetRotation().Inverse()).GetNormalized();
                root.SetTranslation(after.GetTranslation()+delta.RotateVector(root.GetTranslation()-before.GetTranslation()));
                root.SetRotation((delta*root.GetRotation()).GetNormalized());
            }
            OutBoneTransforms.Emplace(leg.Bones[0],root);
        }
        FootRequests.Reset(); FootDebugTargets.Reset(); FootDebugActual.Reset();
        ValidFootHits=DebugGroundIKFeet=DebugPlantedFeet=DebugFootLockReleased=0;
        DebugFootLockError=DebugGroundIKAlpha=0.0;
    }
    else
    {
        SolveLegs(ScaledOutput, MeshWorld, OriginalBody, AdjustedBody, OutBoneTransforms);
    }
    OutBoneTransforms.Sort(FCompareBoneTransformIndex());
}

void FKMAnimNode_SegmentLeg::SolveBody(FComponentSpacePoseContext& Output, const FTransform& MeshWorld, TArray<FTransform>& OriginalBody, TArray<FTransform>& AdjustedBody, TArray<FBoneTransform>& OutBoneTransforms)
{
    TArray<FVector> OriginalWorld, AdjustedWorld;
    TArray<double> Desired;
    const int32 N = TerrainBones.Num();
    OriginalBody.SetNum(N); AdjustedBody.SetNum(N); OriginalWorld.SetNum(N); AdjustedWorld.SetNum(N); Desired.SetNumZeroed(N);
    if (HeightOffsets.Num() != N || SpineHeightValid.Num() != N)
    {
        HeightOffsets.Init(0.0, N);
        SpineHeightValid.Init(0, N);
    }
    if (!ResolvedSettings.EnableFootGroundIK) FootHeightValid.Init(0, Legs.Num());
    if (FootHeights.Num() != Legs.Num() || FootHeightValid.Num() != Legs.Num()) { FootHeights.Init(0.0,Legs.Num()); FootHeightValid.Init(0,Legs.Num()); }
    SpineRequests.SetNum(N); FootRequests.SetNum(Legs.Num());
    FootDebugTargets.SetNum(Legs.Num()); FootDebugActual.SetNum(Legs.Num());
    ValidSpineHits = ValidFootHits = 0;
    bIsSurfacePathApplied = false;
    DebugSurfaceLinkError = DebugSurfaceHeadLift = 0.0;
    SurfaceDebugPath.Reset();
    if (bIsSurfaceTraversalEnabled) SurfaceGuideCS.SetNum(N);
    else SurfaceGuideCS.Reset();
    const double HeightBlend = ResolvedSettings.GroundHeightSmoothTime > 0.f
        ? 1.0-FMath::Exp(-TerrainDt/ResolvedSettings.GroundHeightSmoothTime) : 1.0;
    const double MaxAdjust = FMath::Max(0.f, ResolvedSettings.MaxHeightAdjustment);
    TArray<double> Clearance;
    TArray<int32> LegCounts;
    TArray<uint8> GroundValid;
    Clearance.Init(0.0,N);
    LegCounts.Init(0,N); GroundValid.Init(0,N);
    const double Extension = FMath::Clamp(static_cast<double>(ResolvedSettings.LegExtensionRatio),0.1,1.0);
    const double TerminalRatio = FMath::Clamp(static_cast<double>(ResolvedSettings.TipLengthRatio),0.1,2.0);
    const double Elevation[4] = {ResolvedSettings.UpperElevation, ResolvedSettings.MiddleElevation, ResolvedSettings.LowerElevation, ResolvedSettings.TipElevation};
    for (int32 I = 0; I < N; ++I)
    {
        OriginalBody[I] = Output.Pose.GetComponentSpaceTransform(TerrainBones[I]);
        OriginalWorld[I] = MeshWorld.TransformPosition(OriginalBody[I].GetTranslation());
        if (bIsSurfaceTraversalEnabled) SurfaceGuideCS[I]=OriginalBody[I].GetTranslation();
        SpineRequests[I] = OriginalWorld[I];
        GroundValid[I] = HasGround(SpineGround,I,SpineRequests[I]);
        ValidSpineHits += GroundValid[I] ? 1 : 0;
    }
    // Estimate usable vertical reach AFTER reserving horizontal reach for a
    // naturally splayed leg. A long lateral leg is not a vertical stilt.
    for (int32 L = 0; L < Legs.Num(); ++L)
    {
        const FKMSegmentLegRuntime& Leg = Legs[L];
        const int32 I = TerrainBones.IndexOfByKey(Leg.Body);
        if (I == INDEX_NONE) continue;
        const int32 jointCount = Leg.Bones.Num() - 1;
        TArray<FVector, TInlineAllocator<9>> P;
        P.SetNum(jointCount + 1);
        for (int32 J=0; J<=jointCount; ++J)
            P[J] = MeshWorld.TransformPosition(Output.Pose.GetComponentSpaceTransform(Leg.Bones[J]).GetTranslation());
        TArray<double, TInlineAllocator<8>> Lengths;
        Lengths.SetNum(jointCount);
        for (int32 J=0; J<jointCount-1; ++J) Lengths[J] = FVector::Dist(P[J+1],P[J+2]);
        Lengths.Last() = Lengths[jointCount-2]*TerminalRatio;
        double Reach=0.0, LateralReach=0.0;
        for (int32 J=0; J<jointCount; ++J)
        {
            Reach += Lengths[J];
            const double elevation = SampleLegProfile(Elevation, J, jointCount);
            LateralReach += Lengths[J]*FMath::Cos(FMath::DegreesToRadians(FMath::Clamp(elevation,-85.0,85.0)));
        }
        const FVector Hip = P[1];
        const double HipDrop = OriginalWorld[I].Z-Hip.Z;
        const double Horizontal = FMath::Min(LateralReach,Reach*0.90);
        const double Vertical = FMath::Sqrt(FMath::Max(0.0,FMath::Square(Reach)-FMath::Square(Horizontal)));
        Clearance[I] += HipDrop+Vertical*Extension;
        ++LegCounts[I];
    }
    for (int32 I=0; I<N; ++I) if (LegCounts[I]) Clearance[I] /= LegCounts[I];
    for (int32 I=0; I<N; ++I)
    {
        if (!LegCounts[I])
        {
            // Head/tail get the nearest supported clearance, NOT the nearest
            // bone's offset from its reference pose. Their own ground hit is used.
            int32 Nearest=INDEX_NONE;
            for (int32 J=0; J<N; ++J)
                if (LegCounts[J] && (Nearest==INDEX_NONE || FMath::Abs(J-I)<FMath::Abs(Nearest-I))) Nearest=J;
            if (Nearest!=INDEX_NONE) Clearance[I]=Clearance[Nearest];
        }
        double Z = OriginalWorld[I].Z + ResolvedSettings.BodyHeightOffset;

        if (GroundValid[I]) Z = SpineGround[I].Point.Z + Clearance[I] + ResolvedSettings.BodyHeightOffset;
        else if (SpineHeightValid[I]) Z = HeightOffsets[I]; // hold world height on a transient miss
        if (GroundValid[I] || !SpineHeightValid[I])
        {
            if (I==0) Z+=ResolvedSettings.HeadHeightOffset;
            if (I==N-1) Z+=ResolvedSettings.TailHeightOffset;
        }
        Desired[I] = FMath::Clamp(Z,OriginalWorld[I].Z-MaxAdjust,OriginalWorld[I].Z+MaxAdjust);
    }
    // Smooth absolute world heights, not offsets from a curved reference pose.
    // Preserve a real ground transition by limiting the smoothing to neighbors.
    const double Smooth = FMath::Clamp(static_cast<double>(ResolvedSettings.SpineHeightSmoothing),0.0,1.0);
    if (N>2)
    {
        const int32 Passes = SpineSmoothingIterations;
        for (int32 Pass=0; Pass<Passes; ++Pass)
        {
            const TArray<double> Previous = Desired;
            for (int32 I=1; I<N-1; ++I)
                Desired[I]=FMath::Lerp(Previous[I],(Previous[I-1]+2.0*Previous[I]+Previous[I+1])*0.25,Smooth);
        }
    }
    for (int32 I=0; I<N; ++I)
    {
        double Z=Desired[I];
        if (!ResolvedSettings.EnableSpineGroundAdaptation) { SpineHeightValid[I]=0; Z=OriginalWorld[I].Z; }
        else if (SpineHeightValid[I])
        {
            Z=FMath::Lerp(HeightOffsets[I],Z,HeightBlend);
            {
                const double Rise=MaxBodyRiseSpeed>0.f ? MaxBodyRiseSpeed*TerrainDt : TNumericLimits<double>::Max();
                const double Fall=MaxBodyFallSpeed>0.f ? MaxBodyFallSpeed*TerrainDt : TNumericLimits<double>::Max();
                Z=HeightOffsets[I]+FMath::Clamp(Z-HeightOffsets[I],-Fall,Rise);
            }
        }
        // Avoid snapping the filtered height to a suddenly changed incoming actor Z.
        HeightOffsets[I]=Z;
        SpineHeightValid[I]=ResolvedSettings.EnableSpineGroundAdaptation && (GroundValid[I] || SpineHeightValid[I]);
        AdjustedWorld[I]=OriginalWorld[I];
        AdjustedWorld[I].Z=ResolvedSettings.EnableSpineGroundAdaptation ? HeightOffsets[I] : OriginalWorld[I].Z;
    }
    if (ResolvedSettings.EnableSpineGroundAdaptation && N>1 && (ValidSpineHits>0 || SpineHeightValid.Contains(1)))
    {
        // Fit one continuous chain. Each segment preserves its incoming world
        // length and planar heading; limit both pitch and adjacent pitch delta.
        TArray<double> Pitch, Length;
        TArray<FVector> Flat;
        Pitch.SetNum(N-1); Length.SetNum(N-1); Flat.SetNum(N-1);
        const double MaxPitch=FMath::DegreesToRadians(FMath::Clamp(static_cast<double>(ResolvedSettings.MaxSpinePitch),0.0,85.0));
        const double MaxBend=FMath::DegreesToRadians(FMath::Clamp(static_cast<double>(ResolvedSettings.MaxSpinePitchChange),0.0,85.0));
        for (int32 I=0; I<N-1; ++I)
        {
            const FVector D=OriginalWorld[I+1]-OriginalWorld[I];
            Length[I]=D.Size(); Flat[I]=FVector(D.X,D.Y,0.0).GetSafeNormal();
            if (Flat[I].IsNearlyZero()) Flat[I]=I>0 ? Flat[I-1] : FVector::ForwardVector;
            Pitch[I]=Length[I]>UE_SMALL_NUMBER ? FMath::Clamp(FMath::Asin(FMath::Clamp((AdjustedWorld[I+1].Z-AdjustedWorld[I].Z)/Length[I],-1.0,1.0)),-MaxPitch,MaxPitch) : 0.0;
        }
        for (int32 I=1; I<Pitch.Num(); ++I) Pitch[I]=FMath::Clamp(Pitch[I],Pitch[I-1]-MaxBend,Pitch[I-1]+MaxBend);
        for (int32 I=Pitch.Num()-2; I>=0; --I) Pitch[I]=FMath::Clamp(Pitch[I],Pitch[I+1]-MaxBend,Pitch[I+1]+MaxBend);
        // Anchor XY at the head, but fit vertical translation to ALL targets;
        // this avoids forcing the whole chain to an erroneous head height.
        const TArray<FVector> Targets=AdjustedWorld;
        AdjustedWorld[0]=FVector(OriginalWorld[0].X,OriginalWorld[0].Y,0.0);
        for (int32 I=1; I<N; ++I)
            AdjustedWorld[I]=AdjustedWorld[I-1]+(Flat[I-1]*FMath::Cos(Pitch[I-1])+FVector::UpVector*FMath::Sin(Pitch[I-1]))*Length[I-1];
        double Shift=0.0;
        for (int32 I=0; I<N; ++I) Shift+=Targets[I].Z-AdjustedWorld[I].Z;
        Shift/=N;
        for (FVector& P : AdjustedWorld) P.Z+=Shift;
    }
    if (bIsSurfaceTraversalEnabled && N>1 && SurfaceProbes.Num()>1)
    {
        double supportedClearance=0.0;
        int32 supportedCount=0;
        for (int32 index=0;index<N;++index)
        {
            if (LegCounts[index]>0) { supportedClearance+=Clearance[index]; ++supportedCount; }
        }
        const double clearance = SurfaceBodyClearanceOverride>0.f
            ? static_cast<double>(SurfaceBodyClearanceOverride)
            : FMath::Max(1.0,(supportedCount>0 ? supportedClearance/supportedCount : 1.0)+ResolvedSettings.BodyHeightOffset);
        const double slope = FMath::Tan(FMath::DegreesToRadians(FMath::Clamp(static_cast<double>(SurfaceRampAngle),15.0,75.0)));
        double longestLink=0.0;
        for (int32 index=1;index<N;++index)
            longestLink=FMath::Max(longestLink,FVector::Dist(OriginalWorld[index-1],OriginalWorld[index]));
        const double edgeMargin=FMath::Max(FMath::Clamp(static_cast<double>(SurfaceEdgeMargin),0.0,300.0),
            longestLink*0.5);
        TArray<FVector> route,fitted;
        if (BuildSurfaceRoute(SurfaceProbes,clearance,edgeMargin,slope,route)
            && FitSurfaceChain(SurfaceProbes,route,OriginalWorld,
                FMath::Clamp(static_cast<double>(SurfaceMaxProfileError),10.0,300.0),fitted))
        {
            bIsSurfacePathApplied=true;
            AdjustedWorld=MoveTemp(fitted);
            SurfaceDebugPath=MoveTemp(route);
            DebugSurfaceHeadLift=AdjustedWorld[0].Z-OriginalWorld[0].Z;
            for (int32 index=1;index<N;++index)
                DebugSurfaceLinkError=FMath::Max(DebugSurfaceLinkError,FMath::Abs(
                    FVector::Dist(AdjustedWorld[index-1],AdjustedWorld[index])
                    -FVector::Dist(OriginalWorld[index-1],OriginalWorld[index])));
        }
    }
    for (int32 I = 0; I < N; ++I)
    {
        AdjustedBody[I] = OriginalBody[I];
        if (bIsSurfacePathApplied == false && (!ResolvedSettings.EnableSpineGroundAdaptation || (ValidSpineHits==0 && !SpineHeightValid.Contains(1)))) continue;
        AdjustedBody[I].SetTranslation(MeshWorld.InverseTransformPosition(AdjustedWorld[I]));
        if (N > 1)
        {
            const int32 A = FMath::Max(0,I-1), B = FMath::Min(N-1,I+1);
            const FVector OldDir = MeshWorld.InverseTransformVector(OriginalWorld[B]-OriginalWorld[A]).GetSafeNormal();
            const FVector NewDir = MeshWorld.InverseTransformVector(AdjustedWorld[B]-AdjustedWorld[A]).GetSafeNormal();
            if (!OldDir.IsNearlyZero() && !NewDir.IsNearlyZero()) AdjustedBody[I].SetRotation((FQuat::FindBetweenNormals(OldDir,NewDir)*OriginalBody[I].GetRotation()).GetNormalized());
        }
        OutBoneTransforms.Add(FBoneTransform(TerrainBones[I],AdjustedBody[I]));
    }
}

void FKMAnimNode_SegmentLeg::ResetFootprints()
{
    FootprintTracks.Reset();
    FootprintGround.Reset();
    ClusterReleases.Reset();
    DebugClusterWaiting = DebugClusterReleased = DebugClusterEmergency = 0;
    bIsFootprintMeshPositionValid = false;
    NextFootprintId = 1;
    DebugSharedPlans = 0;
    DebugSharedLandings = 0;
    DebugMaxClusterSpan = 0;
    DebugFootprintContacts = 0;
    DebugFootprintHistory = 0;
    DebugSharedLandingError = 0.0;
}

bool FKMAnimNode_SegmentLeg::IsSharedFootprintsEnabled() const
{
    // V3.25 uses moving procedural endpoints, not fixed footprint contacts.
    return false;
}

void FKMAnimNode_SegmentLeg::PrepareFootprintCycles(const FTransform& meshWorld)
{
    const FVector position = meshWorld.GetLocation();
    const double maxJump = FMath::Max(200.0, static_cast<double>(EffectiveMoveSpeed)*TerrainDt*3.0 + 50.0);
    if (bIsFootprintMeshPositionValid == true
        && FVector::DistSquared(position, PreviousFootprintMeshPosition) > FMath::Square(maxJump))
    {
        ResetFootprints();
    }
    PreviousFootprintMeshPosition = position;
    bIsFootprintMeshPositionValid = true;
    if (FootprintTracks.Num() != Legs.Num())
    {
        FootprintTracks.Init(FFootprintTrack(), Legs.Num());
        FootprintGround.Reset();
    }
    DebugSharedPlans = 0;
    DebugFootprintHistory = 0;
    const double ageLimit = FMath::Clamp(static_cast<double>(ResolvedSettings.SharedFootprintMaxAge), 0.1, 4.0);
    // Release all old contacts before any leg searches, independent of solve order.
    for (int32 index = 0; index < Legs.Num(); ++index)
    {
        FFootprintTrack& track = FootprintTracks[index];
        if (FootPlants[index].bIsParticipationResting)
        {
            track = FFootprintTrack();
            if (FootprintGround.IsValidIndex(index)) FootprintGround[index] = FGroundSample();
            continue;
        }
        const uint32 cycle = RuntimeSteps[index].Serial;
        if (track.bIsCycleValid == false || track.Cycle != cycle)
        {
            if (track.bHasContact == true && FootprintTime - track.Contact.Time <= ageLimit)
            {
                if (track.Released.Num() >= 8)
                {
                    track.Released.RemoveAt(0);
                }
                track.Released.Add(track.Contact);
            }
            track.Cycle = cycle;
            track.bIsCycleValid = true;
            track.bHasContact = false;
            track.bHasPlan = false;
            track.bIsPlanAccepted = false;
            track.bIsPlanRejected = false;
            track.PlanAlpha = 0.0;
            if (FootprintGround.IsValidIndex(index) == true)
            {
                FootprintGround[index] = FGroundSample();
            }
        }
        while (track.Released.Num() > 0 && FootprintTime - track.Released[0].Time > ageLimit)
        {
            track.Released.RemoveAt(0);
        }
        DebugFootprintHistory += track.Released.Num();
    }
}

bool FKMAnimNode_SegmentLeg::IsClusterLandingClear(int32 index, const FFootprint& plan,
    double minDistance, bool bCheckReservations) const
{
    const double gapSq = FMath::Square(FMath::Max(0.5, minDistance));
    for (int32 other = 0; other < Legs.Num(); ++other)
    {
        if (other == index || Legs[other].bLeft != Legs[index].bLeft) continue;
        const FFootPlantState& plant = FootPlants[other];
        const FFootprintTrack& track = FootprintTracks[other];
        // Include unfinished landings; they are already committed endpoints.
        if (plant.bIsAnchorLocked || plant.bIsLanding)
        {
            const FVector point = plant.bIsAnchorLocked ? plant.Anchor : plant.LandingEndWorld;
            if (FVector::DistSquared2D(point, plan.Point) < gapSq) return false;
            if (ResolvedSettings.AllowClusterOverlap == false && track.bHasContact
                && track.Contact.ClusterId == plan.ClusterId) return false;
        }
        if (bCheckReservations && track.bHasPlan && track.bIsPlanRejected == false
            && FVector::DistSquared2D(track.Plan.Point, plan.Point) < gapSq) return false;
    }
    return true;
}

bool FKMAnimNode_SegmentLeg::FindSharedFootprint(int32 index, const FTransform& meshWorld, const FVector& predictedHip,
    const FVector& predictedLanding, const FVector& forward, const FVector& lateral, double restWidth,
    double reach, double secondsUntilLanding, FFootprint& result) const
{
    const FKMSegmentLegRuntime& leg = Legs[index];
    const FFootprintTrack& own = FootprintTracks[index];
    const double probability = FMath::Clamp(static_cast<double>(ResolvedSettings.FootprintReuseProbability), 0.0, 1.0);
    if (probability <= 0.0 || (0.5 + 0.5*HeavyCycleNoise(leg.PairIndex, own.Cycle, leg.bLeft ? 32u : 33u)) >= probability)
        return false;
    const int32 maxCount = FMath::Clamp(ResolvedSettings.SharedFootprintLegCount, 2, 6);
    if (maxCount == 2 && ResolvedSettings.AllowClusterOverlap == false)
    {
        const int32 front = Legs[index].Neighbors[0];
        if (FootprintTracks.IsValidIndex(front) == false || reach <= UE_SMALL_NUMBER
            || FootPlants[front].bIsParticipationResting)
        {
            return false;
        }
        const FFootprintTrack& track = FootprintTracks[index];
        const double radius = reach*FMath::Clamp(static_cast<double>(ResolvedSettings.SharedFootprintSearchRatio), 0.1, 1.5);
        const double ageLimit = FMath::Clamp(static_cast<double>(ResolvedSettings.SharedFootprintMaxAge), 0.1, 4.0);
        const FVector predictedHipCS = meshWorld.InverseTransformPosition(predictedHip);
        const FVector predictedLandingCS = meshWorld.InverseTransformPosition(predictedLanding);
        double best = TNumericLimits<double>::Max();
        bool bFound = false;
        const FFootprintTrack& source = FootprintTracks[front];
        // Tail-to-head swing timing often means the foreleg is just about to
        // release when the follower starts its swing. Reserve its confirmed
        // contact too, but only if its scheduled release precedes our landing.
        // Occupancy is checked again at the actual touchdown.
        const FOrganicStep& frontStep = RuntimeSteps[front];
        const double releaseSeconds = (1.0 - frontStep.Phase)
            / FMath::Max(0.01, EffectiveWalkFrequency*frontStep.Rate);
        const bool bCanReserveContact = source.bHasContact == true && frontStep.Phase >= frontStep.Swing
            && FootPlants[front].bAdaptiveCycle == false && releaseSeconds < secondsUntilLanding;
        for (int32 i = source.Released.Num() - 1 + (bCanReserveContact ? 1 : 0); i >= 0; --i)
        {
            const bool bCurrentContact = i == source.Released.Num();
            const FFootprint& candidate = bCurrentContact ? source.Contact : source.Released[i];
            if (candidate.Id <= track.LastUsedSource || FootprintTime - candidate.Time > ageLimit)
            {
                continue;
            }
            const FVector point = meshWorld.InverseTransformPosition(candidate.Point);
            const FVector offset = point - predictedHipCS;
            // Same-side, reachable, and no excessive backwards reach or lateral drift.
            if (offset.SizeSquared() > FMath::Square(reach*0.96)
                || FVector::DotProduct(offset, forward) < -reach*0.20
                || FVector::DotProduct(offset, lateral) < restWidth*0.25
                || FVector::DistSquared2D(point, predictedLandingCS) > FMath::Square(radius))
            {
                continue;
            }
            // Do not reuse a contact still occupied by the leading leg. This is
            // checked again before touchdown, against the previous solved anchor.
            const FFootPlantState& frontPlant = FootPlants[front];
            if (bCurrentContact == false && frontPlant.bIsAnchorLocked == true && frontPlant.bSwing == false
                && FVector::DistSquared2D(meshWorld.InverseTransformPosition(frontPlant.Anchor), point) < FMath::Square(reach*0.10))
            {
                continue;
            }
            const double score = FVector::DistSquared(point, predictedLandingCS);
            if (score < best)
            {
                best = score;
                result = candidate;
                bFound = true;
            }
        }
        return bFound;
    }
    if (reach <= UE_SMALL_NUMBER) return false;
    const double radius = reach*FMath::Clamp(static_cast<double>(ResolvedSettings.SharedFootprintSearchRatio), 0.1, 1.5);
    const double ageLimit = FMath::Clamp(static_cast<double>(ResolvedSettings.SharedFootprintMaxAge), 0.1, 4.0);
    const double clusterRadius = FMath::Clamp(static_cast<double>(ResolvedSettings.FootprintClusterRadius), 0.0, 50.0);
    const FVector hipCS = meshWorld.InverseTransformPosition(predictedHip);
    const FVector landingCS = meshWorld.InverseTransformPosition(predictedLanding);
    double best = TNumericLimits<double>::Max();
    bool bFound = false;
    for (int32 front = leg.Neighbors[0], visited = 0;
        Legs.IsValidIndex(front) && visited < maxCount - 1;
        front = Legs[front].Neighbors[0], ++visited)
    {
        const FKMSegmentLegRuntime& sourceLeg = Legs[front];
        const int32 pairDistance = leg.PairIndex - sourceLeg.PairIndex;
        if (sourceLeg.bLeft != leg.bLeft || pairDistance <= 0 || pairDistance >= maxCount
            || FootPlants[front].bIsParticipationResting) continue;
        const FFootprintTrack& source = FootprintTracks[front];
        const FOrganicStep& frontStep = RuntimeSteps[front];
        const double releaseSeconds = (1.0 - frontStep.Phase)/FMath::Max(0.01, EffectiveWalkFrequency*frontStep.Rate);
        const bool bCurrent = source.bHasContact && (ResolvedSettings.AllowClusterOverlap
            || (frontStep.Phase >= frontStep.Swing && FootPlants[front].bAdaptiveCycle == false && releaseSeconds < secondsUntilLanding));
        for (int32 n = source.Released.Num() - 1 + (bCurrent ? 1 : 0); n >= 0; --n)
        {
            const FFootprint& candidate = n == source.Released.Num() ? source.Contact : source.Released[n];
            const int32 depth = leg.PairIndex - candidate.OriginPair;
            if (candidate.ClusterId == 0 || candidate.ClusterId <= own.LastUsedCluster
                || depth <= 0 || depth >= FMath::Min(maxCount, candidate.ClusterSize)
                || FootprintTime - candidate.ClusterTime > ageLimit || FootprintTime - candidate.Time > ageLimit)
                continue;
            const FClusterReleaseState* gate = ClusterReleases.Find(candidate.ClusterId);
            if (gate != nullptr && gate->ReleaseTime >= 0.0)
                continue;
            FFootprint plan = candidate;
            // Slots are anchored to the original world-space center, never to
            // a follower's shifted point; this prevents accumulated drift.
            const double slot = ResolvedSettings.AllowClusterOverlap
                ? clusterRadius*static_cast<double>(depth)/FMath::Max(1, candidate.ClusterSize - 1) : 0.0;
            plan.Point = candidate.ClusterCenter - candidate.ClusterForward*slot;
            const FVector pointCS = meshWorld.InverseTransformPosition(plan.Point);
            const FVector offset = pointCS - hipCS;
            if (offset.SizeSquared() > FMath::Square(reach*0.96)
                || FVector::DotProduct(offset, forward) < -reach*0.20
                || FVector::DotProduct(offset, lateral) < restWidth*0.25
                || FVector::DistSquared2D(pointCS, landingCS) > FMath::Square(radius))
                continue;
            // During planning a current contact can release before touchdown;
            // all actual reserved and planted endpoints are checked again.
            if (ResolvedSettings.AllowClusterOverlap && IsClusterLandingClear(index, plan, 1.0, true) == false)
                continue;
            if (ResolvedSettings.AllowClusterOverlap == false)
            {
                bool bAlreadyReserved = false;
                for (int32 other = 0; other < FootprintTracks.Num(); ++other)
                {
                    const FFootprintTrack& reservation = FootprintTracks[other];
                    if (other != index && Legs[other].bLeft == leg.bLeft
                        && reservation.bHasPlan && reservation.bIsPlanRejected == false
                        && reservation.Plan.ClusterId == plan.ClusterId)
                    {
                        bAlreadyReserved = true;
                        break;
                    }
                }
                if (bAlreadyReserved) continue;
            }
            const double score = FVector::DistSquared(pointCS, landingCS)
                / (1.0 + 0.12*static_cast<double>(depth - 1));
            if (score < best)
            {
                best = score;
                result = plan;
                bFound = true;
            }
        }
    }
    return bFound;
}

bool FKMAnimNode_SegmentLeg::IsDynamicParticipationEnabled() const
{
    // This is a gait policy, not a shared world-space IK destination.
    // It also operates in virtual-speed preview and with Foot Lock disabled.
    return IsHeavyCoordinatedTiming() && ResolvedSettings.EnableSharedFootprints
        && ResolvedSettings.EnableWalking && ResolvedSettings.LegParticipationRatio < 0.999f;
}

bool FKMAnimNode_SegmentLeg::IsRestClusterTimedReleaseEnabled() const
{
    return IsDynamicParticipationEnabled() == true
        && ResolvedSettings.bIsRestClusteringEnabled == true
        && ResolvedSettings.bIsRestClusterTimedReleaseEnabled == true
        && ResolvedSettings.RestClusterStrength > UE_SMALL_NUMBER;
}

bool FKMAnimNode_SegmentLeg::IsRestHandoffEnabled() const
{
    return IsRestClusterTimedReleaseEnabled() == true
        && ResolvedSettings.bIsRestHandoffEnabled == true;
}

void FKMAnimNode_SegmentLeg::UpdateLegParticipation()
{
    const int32 count = Legs.Num();
    const double dt = FMath::Clamp(TerrainDt, 0.0, 0.25);
    const bool bDynamic = IsDynamicParticipationEnabled();
    const double ratio = FMath::Clamp(static_cast<double>(ResolvedSettings.LegParticipationRatio), bDynamic ? 0.16 : 0.4, 1.0);
    const bool bEnabled = IsHeavyCoordinatedTiming() && ResolvedSettings.EnableWalking
        && EffectiveMoveSpeed >= MinWalkSpeed && WalkWeight > 0.5
        && (EnableTestWalking == false || FreezeWalkingPhase == false)
        && OrganicSteps.Num() == count;
    const int32 desired = bEnabled
        ? FMath::Clamp(FMath::RoundToInt(static_cast<double>(count)*ratio), FMath::Min(3, count), count) : count;
    DebugParticipationTarget = desired;
    const bool bTimedRelease = bEnabled && IsRestClusterTimedReleaseEnabled() && desired < count;
    const bool bRestHandoff = bTimedRelease && IsRestHandoffEnabled();
    const bool bSlipRelease = bRestHandoff && ResolvedSettings.bIsRestSlipReleaseEnabled;
    const double slipLimit = FMath::Clamp(static_cast<double>(ResolvedSettings.RestSlipDistanceRatio), 0.10, 1.50);
    const double encounterRatio = FMath::Clamp(static_cast<double>(ResolvedSettings.RestEncounterDistanceRatio), 0.10, 0.80);
    const double maxRestHold = FMath::Clamp(static_cast<double>(ResolvedSettings.RestMaxHoldTime), 0.05, 1.0);
    // Permit a tiny exchange reserve, not an uncontrolled mass wake.
    const int32 maxHandoffActive = FMath::Min(count, desired+FMath::Clamp(FMath::CeilToInt(count*0.05), 1, 2));
    const int32 maxConcurrentWakes = FMath::Clamp(FMath::CeilToInt(count*0.10), 1, 3);
    const double clusterReleaseInterval = FMath::Clamp(static_cast<double>(ResolvedSettings.RestClusterReleaseInterval), 0.0, 0.20);
    DebugRestClusterReleased = 0;
    DebugRestEncounterWakes = DebugRestTimeoutWakes = DebugRestHandoffDeferred = 0;
    DebugRestSlipWakes = 0;
    DebugRestSlipMaxRatio = 0.0;
    int32 activeCount = 0;
    int32 wakingCount = 0;
    int32 activeSide[2] = {0, 0};
    int32 totalSide[2] = {0, 0};

    for (int32 index = 0; index < count; ++index)
    {
        FFootPlantState& plant = FootPlants[index];
        const int32 side = Legs[index].bLeft ? 0 : 1;
        ++totalSide[side];
        plant.ParticipationAge = FMath::Min(60.0, plant.ParticipationAge + dt);
        if (bSlipRelease == false || plant.bIsParticipationResting == false || plant.bParticipationStartValid == false)
        {
            plant.ResetRestSlip();
        }
        else
        {
            DebugRestSlipMaxRatio = FMath::Max(DebugRestSlipMaxRatio, plant.GetRestSlipRatio());
        }
        if (bTimedRelease == false || plant.bIsParticipationResting == false || plant.bParticipationStartValid == false)
        {
            plant.ResetRestClusterRelease();
        }
        else if (plant.RestClusterReleaseGroupId != 0)
        {
            plant.RestClusterReleaseDelay = FMath::Max(0.0, plant.RestClusterReleaseDelay-dt);
            // The legacy visual-release clock remains independent; the
            // handoff mode instead waits for actual participation release.
            plant.RestClusterPoseReleaseRemaining = FMath::Max(-1.0, plant.RestClusterPoseReleaseRemaining-dt);
        }
        if (plant.bIsParticipationWaking && plant.ParticipationAge >= plant.ParticipationWakeDuration)
        {
            plant.bIsParticipationWaking = false;
            plant.bIsRestHandoffWake = false;
            plant.bParticipationStartValid = false;
            plant.ParticipationAge = 0.0;
        }
        if (plant.bIsParticipationResting == false)
        {
            ++activeCount;
            ++activeSide[side];
            if (plant.bIsParticipationWaking) ++wakingCount;
        }
    }

    auto Wake = [&](int32 index)
    {
        FFootPlantState& plant = FootPlants[index];
        // Advance the staggered group schedule on an actual wake.
        // The legacy independent visual timer is not postponed.
        if (bTimedRelease == true && plant.RestClusterReleaseGroupId != 0)
        {
            const uint64 groupId = plant.RestClusterReleaseGroupId;
            plant.ResetRestClusterRelease();
            for (FFootPlantState& other : FootPlants)
            {
                if (other.RestClusterReleaseGroupId != groupId || other.bIsParticipationResting == false)
                    continue;
                other.bIsRestClusterReleaseStarted = true;
                other.RestClusterReleaseDelay = clusterReleaseInterval;
            }
            ++DebugRestClusterReleased;
        }
        plant.ResetRestSlip();
        plant.bIsParticipationResting = false;
        plant.bIsParticipationWaking = plant.bParticipationStartValid;
        plant.bIsRestHandoffWake = false;
        plant.ParticipationAge = 0.0;
        plant.ParticipationWakeDuration = FMath::Clamp(0.45/FMath::Max(0.1, EffectiveWalkFrequency), 0.10, 0.24);
        ++activeCount;
        ++activeSide[Legs[index].bLeft ? 0 : 1];
        if (plant.bIsParticipationWaking) ++wakingCount;
    };
    auto IsCompressed = [&](int32 index)
    {
        const FKMSegmentLegRuntime& leg = Legs[index];
        for (int32 slot = 0; slot < 2; ++slot)
        {
            const int32 neighbor = leg.Neighbors[slot];
            if (HipPositions.IsValidIndex(neighbor) && HipPositions.IsValidIndex(index)
                && leg.RefGap[slot] > UE_SMALL_NUMBER
                && FVector::Dist(HipPositions[index], HipPositions[neighbor]) < leg.RefGap[slot]*0.72)
                return true;
        }
        return false;
    };
    auto IsTouchdown = [&](int32 index)
    {
        const FFootPlantState& plant = FootPlants[index];
        if (OrganicSteps.IsValidIndex(index) == false || plant.bParticipationHasNominalPhase == false)
            return false;
        const FOrganicStep& step = OrganicSteps[index];
        // Only the first evaluated stance frame after a nominal swing.
        return plant.bParticipationWasNominalSwing && step.Phase >= step.Swing;
    };

    DebugFootprintGroups = DebugGroupWaiting = DebugGroupHandoffs = 0;
    if (bEnabled && bDynamic && desired < count)
    {
        // No fixed groups, slots, waiting for an anchor, or phase overrides.
        // Rest is a pose, not a load-bearing world contact. The ratio is a
        // soft population target; a handoff may briefly exceed that target.
        const double cycleTime = 1.0/FMath::Max(0.1, EffectiveWalkFrequency);
        const bool bNeedsGround = ResolvedSettings.EnableFootGroundIK && EnableTestWalking == false;
        auto IsResting = [&](int32 index)
        {
            return FootPlants.IsValidIndex(index) && FootPlants[index].bIsParticipationResting;
        };
        auto IsSupporting = [&](int32 index)
        {
            if (FootPlants.IsValidIndex(index) == false) return false;
            const FFootPlantState& plant = FootPlants[index];
            const FOrganicStep& step = OrganicSteps[index];
            return plant.bIsParticipationResting == false && plant.bIsParticipationWaking == false
                && step.Phase >= step.Swing && (bNeedsGround == false || plant.bGroundReachable);
        };
        auto StanceProgress = [&](int32 index)
        {
            const FOrganicStep& step = OrganicSteps[index];
            return FMath::Clamp((step.Phase-step.Swing)/FMath::Max(0.01, 1.0-step.Swing), 0.0, 1.0);
        };
        auto CanStartSwing = [&](int32 index)
        {
            const FOrganicStep& step = OrganicSteps[index];
            const FFootPlantState& plant = FootPlants[index];
            // Resume only near nominal toe-off, never midway through swing.
            return step.Phase >= FMath::Max(0.93, step.Swing)
                || (step.Phase < step.Swing && ((plant.bParticipationHasNominalPhase
                    && plant.bParticipationWasNominalSwing == false) || step.Phase <= step.Swing*0.12));
        };
        auto ContactProximity = [&](int32 index, int32 other)
        {
            if (FootPlants.IsValidIndex(other) == false) return 0.0;
            const FFootPlantState& a = FootPlants[index];
            const FFootPlantState& b = FootPlants[other];
            if (a.bHasActualFoot == false || b.bHasActualFoot == false
                || (bNeedsGround && (a.bGroundReachable == false || b.bGroundReachable == false))) return 0.0;
            const double gap = FMath::Max(a.ParticipationHipGapWorld, b.ParticipationHipGapWorld);
            if (gap <= UE_SMALL_NUMBER) return 0.0;
            const double distance = FVector::Dist(a.LastActualFootWorld, b.LastActualFootWorld);
            return 1.0 - FMath::SmoothStep(gap*0.10, gap*0.80, distance);
        };

        auto EncounterScore = [&](int32 index, int32 other)
        {
            if (bRestHandoff == false || FootPlants.IsValidIndex(other) == false) return 0.0;
            const FFootPlantState& resting = FootPlants[index];
            const FFootPlantState& moving = FootPlants[other];
            const FOrganicStep& step = OrganicSteps[other];
            // Same-side neighboring legs only. A late swing or an actual
            // supporting contact may hand off; another rest/wake cannot.
            if (moving.bIsParticipationResting == true || moving.bIsParticipationWaking == true
                || resting.bHasActualFoot == false || moving.bHasActualFoot == false
                || (bNeedsGround && (resting.bGroundReachable == false || moving.bGroundReachable == false))) return 0.0;
            const bool bLateSwing = step.Phase < step.Swing
                && step.Phase >= step.Swing*0.65;
            if (IsSupporting(other) == false && bLateSwing == false) return 0.0;
            const double gap = FMath::Max(resting.ParticipationHipGapWorld, moving.ParticipationHipGapWorld);
            if (gap <= UE_SMALL_NUMBER) return 0.0;
            const double distance = FVector::Dist(resting.LastActualFootWorld, moving.LastActualFootWorld);
            if (distance > gap*encounterRatio) return 0.0;
            const bool bSamplesValid = resting.bHasPreviousActualFoot && moving.bHasPreviousActualFoot;
            const double previousDistance = bSamplesValid
                ? FVector::Dist(resting.PreviousActualFootWorld, moving.PreviousActualFootWorld) : distance;
            const bool bApproaching = bSamplesValid
                && previousDistance-distance > gap*FMath::Max(0.001, dt*0.08);
            // Very close actual endpoints can hand off even if the closing
            // motion happened between the sampled evaluations.
            const bool bVeryClose = distance <= gap*0.12;
            if (bApproaching == false && bVeryClose == false) return 0.0;
            return 1.0+(1.0-FMath::Clamp(distance/(gap*encounterRatio), 0.0, 1.0));
        };

        // Preserve ordinary toe-off selection, with a bounded immediate
        // recovery path for encounter/timeout. Nominal clocks never reset.
        int32 wakeIndex = INDEX_NONE;
        int32 wakePriority = -1;
        int32 encounterDonor = INDEX_NONE;
        bool bWakeWithHandoff = false;
        bool bWakeByEncounter = false;
        bool bWakeBySlip = false;
        double wakeScore = -TNumericLimits<double>::Max();
        for (int32 index = 0; index < count; ++index)
        {
            const FFootPlantState& plant = FootPlants[index];
            const FKMSegmentLegRuntime& leg = Legs[index];
            if (plant.bIsParticipationResting == false) continue;
            const bool bNominalEligible = CanStartSwing(index)
                && plant.ParticipationAge >= FMath::Clamp(cycleTime*0.30, 0.06, 0.20);
            const int32 side = leg.bLeft ? 0 : 1;
            const int32 front = leg.Neighbors[0], rear = leg.Neighbors[1];
            const bool bGroundLost = bNeedsGround && plant.bGroundReachable == false;
            const bool bTurn = IsCompressed(index);
            const bool bHandoff = (IsSupporting(front) && StanceProgress(front) > 0.45)
                || (IsSupporting(rear) && StanceProgress(rear) > 0.45);
            const double ageCycles = plant.ParticipationAge/FMath::Max(0.02, cycleTime);
            const double ageGoal = FMath::Lerp(1.0, 2.0, 0.5 + 0.5*HeavyCycleNoise(
                leg.PairIndex, OrganicSteps[index].Serial, leg.bLeft ? 50u : 51u));
            const bool bUnderBudget = activeCount < desired;
            const bool bClusterScheduled = bTimedRelease && plant.RestClusterReleaseGroupId != 0;
            const bool bClusterReady = bClusterScheduled && plant.RestClusterReleaseDelay <= UE_SMALL_NUMBER;
            const bool bReleaseInterval = bClusterScheduled && plant.bIsRestClusterReleaseStarted
                && bClusterReady == false;
            const double frontEncounter = EncounterScore(index, front);
            const double rearEncounter = EncounterScore(index, rear);
            const bool bEncounter = FMath::Max(frontEncounter, rearEncounter) > 0.0;
            const int32 donor = bEncounter ? (frontEncounter >= rearEncounter ? front : rear) : INDEX_NONE;
            const bool bMaxHoldExpired = bRestHandoff && plant.ParticipationAge >= maxRestHold;
            const bool bTimeout = bRestHandoff && (bClusterReady || bMaxHoldExpired);
            const double slipRatio = bSlipRelease ? plant.GetRestSlipRatio() : 0.0;
            const bool bSlipExpired = bSlipRelease && plant.bHasRestSlipSample
                && (bNeedsGround == false || plant.bGroundReachable)
                && slipRatio >= slipLimit;
            // A recently captured pose gets a brief stable interval. The
            // actual encounter/timeout may start a recovery at any phase.
            const bool bForcedRequest = bRestHandoff && plant.bParticipationStartValid
                && plant.ParticipationAge >= 0.035 && bReleaseInterval == false
                && (bEncounter || bTimeout || bSlipExpired);
            const bool bForcedWake = bForcedRequest && activeCount < maxHandoffActive
                && wakingCount < maxConcurrentWakes;
            if (bForcedRequest == true && bForcedWake == false) ++DebugRestHandoffDeferred;
            if (bNominalEligible == false && bForcedWake == false) continue;
            if (bRestHandoff == true && bReleaseInterval == true && bGroundLost == false && bTurn == false) continue;
            // Ordinary rotation still uses the original phase and budget.
            const bool bRotate = activeCount == desired && wakingCount == 0 && bReleaseInterval == false
                && ((bHandoff && ageCycles >= 0.65) || ageCycles >= ageGoal || bClusterReady);
            if (bForcedWake == false && bUnderBudget == false && bRotate == false && bGroundLost == false && bTurn == false) continue;
            const double sideDeficit = ratio - static_cast<double>(activeSide[side])/FMath::Max(1, totalSide[side]);
            const double proximity = FMath::Max(ContactProximity(index, front), ContactProximity(index, rear));
            const double score = ageCycles + 2.0*sideDeficit + (bHandoff ? 0.8 : 0.0)
                + 0.45*proximity + (IsResting(front) && IsResting(rear) ? 0.5 : 0.0)
                + (bGroundLost ? 5.0 : 0.0) + (bTurn ? 2.0 : 0.0)
                + (bClusterReady && bRotate ? 3.0 : 0.0)
                + (bSlipExpired ? 2.0*FMath::Clamp(slipRatio/slipLimit-1.0, 0.0, 3.0) : 0.0);
            // Keep the maximum-rest fairness rule. Then prioritize a leg
            // exceeding its slide budget, then encounters and group timers.
            // All paths retain the existing wake reserve and group stagger.
            const int32 priority = bForcedWake ? (bMaxHoldExpired ? 4 : (bSlipExpired ? 3 : (bEncounter ? 2 : 1))) : 0;
            if (priority > wakePriority || (priority == wakePriority && score > wakeScore))
            {
                wakePriority = priority;
                wakeScore = score;
                wakeIndex = index;
                bWakeWithHandoff = bForcedWake;
                bWakeByEncounter = bForcedWake && bEncounter;
                bWakeBySlip = bForcedWake && bSlipExpired && bMaxHoldExpired == false;
                encounterDonor = bWakeByEncounter ? donor : INDEX_NONE;
            }
        }
        if (wakeIndex != INDEX_NONE)
        {
            Wake(wakeIndex);
            FFootPlantState& wakePlant = FootPlants[wakeIndex];
            wakePlant.ParticipationWakeDuration = FMath::Clamp(cycleTime*0.20, 0.035, 0.12);
            if (bWakeWithHandoff == true && wakePlant.bIsParticipationWaking == true)
            {
                wakePlant.bIsRestHandoffWake = true;
                wakePlant.ParticipationWakeDuration = FMath::Clamp(static_cast<double>(ResolvedSettings.RestWakeSwingTime), 0.04, 0.20);
                if (bWakeBySlip == true) ++DebugRestSlipWakes;
                else if (bWakeByEncounter == true) ++DebugRestEncounterWakes;
                else ++DebugRestTimeoutWakes;
            }
            ++DebugGroupHandoffs;
        }

        // Retire during load/push, not necessarily at touchdown. Capture
        // whichever contact pose the normal gait is currently producing.
        // Nearby same-side legs can naturally keep different stance angles.
        if (activeCount > desired)
        {
            // During a recovery, keep at least one existing stance per side.
            // A lifting leg has not accepted the load yet.
            int32 supportingSide[2] = {0, 0};
            if (bRestHandoff == true && wakingCount > 0)
            {
                for (int32 index = 0; index < count; ++index)
                {
                    if (IsSupporting(index) == true) ++supportingSide[Legs[index].bLeft ? 0 : 1];
                }
            }
            int32 restIndex = INDEX_NONE;
            double restScore = -TNumericLimits<double>::Max();
            for (int32 index = 0; index < count; ++index)
            {
                const FFootPlantState& plant = FootPlants[index];
                const FKMSegmentLegRuntime& leg = Legs[index];
                const int32 side = leg.bLeft ? 0 : 1;
                if (plant.bIsParticipationResting || plant.bIsParticipationWaking
                    || plant.ParticipationAge < FMath::Clamp(cycleTime*0.40, 0.08, 0.25)
                    || OrganicSteps[index].Phase < OrganicSteps[index].Swing
                    || (bNeedsGround && plant.bGroundReachable == false)
                    || activeSide[side] <= 1 || IsCompressed(index)
                    || (bRestHandoff == true && wakingCount > 0 && supportingSide[side] <= 1)) continue;
                const double progress = StanceProgress(index);
                if (progress < 0.24 || progress > 0.87) continue;
                const int32 front = leg.Neighbors[0], rear = leg.Neighbors[1];
                // Limit very long inactive chains, but do not partition the
                // body. The bound scales with the requested participation.
                int32 run = 1;
                for (int32 slot = 0; slot < 2; ++slot)
                {
                    for (int32 other = leg.Neighbors[slot]; IsResting(other) && run <= count;
                        other = Legs[other].Neighbors[slot]) ++run;
                }
                const int32 maxRun = FMath::Clamp(FMath::CeilToInt(1.0/ratio), 2, 7);
                if (run > maxRun) continue;
                const double proximity = FMath::Max(ContactProximity(index, front), ContactProximity(index, rear));
                const double phaseGoal = FMath::Lerp(0.43, 0.73, 0.5 + 0.5*HeavyCycleNoise(
                    leg.PairIndex, OrganicSteps[index].Serial, leg.bLeft ? 52u : 53u));
                const double sideLoad = static_cast<double>(activeSide[side])/FMath::Max(1, totalSide[side]);
                const double score = plant.ParticipationAge/FMath::Max(0.02, cycleTime)
                    + 1.3*proximity + 0.55*sideLoad - FMath::Abs(progress-phaseGoal)
                    + (IsSupporting(front) || IsSupporting(rear) ? 0.35 : 0.0)
                    - (IsResting(leg.Opposite) ? 0.35 : 0.0)
                    + (index == encounterDonor ? 4.0 : 0.0);
                if (score > restScore)
                {
                    restScore = score;
                    restIndex = index;
                }
            }
            if (restIndex != INDEX_NONE)
            {
                FFootPlantState& plant = FootPlants[restIndex];
                plant.bIsParticipationResting = true;
                plant.bIsParticipationWaking = false;
                plant.bParticipationStartValid = false;
                plant.ParticipationAge = 0.0;
                --activeCount;
                --activeSide[Legs[restIndex].bLeft ? 0 : 1];
            }
        }
        // Count actual neighboring close pairs, not authored groups.
        for (int32 index = 0; index < count; ++index)
        {
            const int32 rear = Legs[index].Neighbors[1];
            if (ContactProximity(index, rear) > 0.65) ++DebugFootprintGroups;
        }
        DebugGroupWaiting = FMath::Max(0, desired-activeCount);
        DebugParticipationActive = activeCount;
        DebugParticipationResting = count-activeCount;
        DebugParticipationWaking = wakingCount;
        return;
    }

    if (desired == count)
    {
        // Ratio 1, stop, or phase scrub returns every leg to ordinary gait.
        for (int32 index = 0; index < count; ++index)
        {
            if (FootPlants[index].bIsParticipationResting) Wake(index);
        }
    }
    else
    {
        int32 wakeIndex = INDEX_NONE;
        double wakeScore = -1.0;
        const double rotationTime = FMath::Clamp(3.0/FMath::Max(0.1, EffectiveWalkFrequency), 0.65, 1.50);
        for (int32 index = 0; index < count; ++index)
        {
            const FFootPlantState& plant = FootPlants[index];
            if (plant.bIsParticipationResting == false) continue;
            const bool bTurn = IsCompressed(index);
            const bool bGroundLost = ResolvedSettings.EnableFootGroundIK && EnableTestWalking == false
                && plant.bGroundReachable == false && plant.ParticipationAge > 0.15;
            const double ageGoal = rotationTime*(1.0 + 0.18*HeavyCycleNoise(Legs[index].PairIndex,
                OrganicSteps[index].Serial, Legs[index].bLeft ? 40u : 41u));
            // Ordinary rotation rejoins at the gait's own touchdown. No
            // emergency phase change; urgent configuration changes only blend.
            const bool bRotate = activeCount == desired && wakingCount == 0
                && plant.ParticipationAge >= ageGoal && IsTouchdown(index);
            if (activeCount >= desired && bTurn == false && bGroundLost == false && bRotate == false)
                continue;
            const double score = plant.ParticipationAge + (bTurn ? 100.0 : 0.0)
                + (bGroundLost ? 200.0 : 0.0);
            if (score > wakeScore)
            {
                wakeScore = score;
                wakeIndex = index;
            }
        }
        if (wakeIndex != INDEX_NONE)
        {
            Wake(wakeIndex);
        }
        else if (activeCount > desired)
        {
            int32 restIndex = INDEX_NONE;
            double restScore = -1.0;
            for (int32 index = 0; index < count; ++index)
            {
                const FFootPlantState& plant = FootPlants[index];
                const FKMSegmentLegRuntime& leg = Legs[index];
                const int32 side = leg.bLeft ? 0 : 1;
                if (plant.bIsParticipationResting || plant.bIsParticipationWaking
                    || plant.ParticipationAge < 0.22 || IsTouchdown(index) == false
                    || activeSide[side] <= FMath::Min(2, totalSide[side]) || IsCompressed(index))
                    continue;
                // Keep walking legs distributed and never rest both sides of
                // a segment when a majority are meant to remain active.
                const int32 front = leg.Neighbors[0], rear = leg.Neighbors[1];
                auto IsResting = [&](int32 other)
                {
                    return FootPlants.IsValidIndex(other) && FootPlants[other].bIsParticipationResting;
                };
                if ((IsResting(front) && IsResting(rear))
                    || (IsResting(front) && IsResting(Legs[front].Neighbors[0]))
                    || (IsResting(rear) && IsResting(Legs[rear].Neighbors[1]))
                    || (ratio >= 0.5 && IsResting(leg.Opposite)))
                    continue;
                const double sideBias = static_cast<double>(activeSide[side])/FMath::Max(1, totalSide[side]);
                const double score = plant.ParticipationAge + 0.5*sideBias
                    + 0.12*(1.0 + HeavyCycleNoise(leg.PairIndex, OrganicSteps[index].Serial, leg.bLeft ? 42u : 43u));
                if (score > restScore)
                {
                    restScore = score;
                    restIndex = index;
                }
            }
            if (restIndex != INDEX_NONE)
            {
                FFootPlantState& plant = FootPlants[restIndex];
                plant.bIsParticipationResting = true;
                plant.bIsParticipationWaking = false;
                // The solver will capture the current *landed* procedural
                // target, then reject the reservation if there is no ground.
                plant.bParticipationStartValid = false;
                plant.ParticipationAge = 0.0;
                --activeCount;
            }
        }
    }
    DebugParticipationActive = activeCount;
    DebugParticipationResting = count - activeCount;
    DebugParticipationWaking = wakingCount;
}

void FKMAnimNode_SegmentLeg::UpdateAdaptiveSteps(const FTransform& meshWorld)
{
    // Last evaluated phase is essential: once the nominal clock wraps,
    // its new serial must not invalidate a still-held world-space contact.
    const TArray<FOrganicStep> previousSteps = RuntimeSteps;
    RuntimeSteps = OrganicSteps;
    DebugClusterWaiting = DebugClusterReleased = DebugClusterEmergency = 0;
    DebugAdaptiveReleased = DebugAdaptiveEmergency = DebugAdaptiveDeferred = DebugAdaptiveActive = 0;
    DebugMaxStanceReach = 0.0;
    DebugMaxRearLag = 0.0;
    DebugRearReleased = DebugCatchUpSwings = 0;
    const double dt = FMath::Clamp(TerrainDt, 0.0, 0.25);
    const bool bEnabled = IsHeavyCoordinatedTiming() && ResolvedSettings.AdaptiveFootRelease
        && ResolvedSettings.EnableFootGroundIK && EnableTestWalking == false
        && ResolvedSettings.EnableWalking && EffectiveMoveSpeed >= MinWalkSpeed
        && RuntimeSteps.Num() == Legs.Num();
    const double minimumStance = FMath::Clamp(static_cast<double>(ResolvedSettings.MinimumStanceTime), 0.0, 0.30);
    const double threshold = FMath::Clamp(static_cast<double>(ResolvedSettings.ReleaseReachRatio), 0.65, 0.98);
    const double prediction = FMath::Clamp(static_cast<double>(ResolvedSettings.ReleasePredictionTime), 0.0, 0.12);
    const double rearLimit = FMath::Clamp(static_cast<double>(ResolvedSettings.MaxRearLagRatio), 0.10, 0.80);
    const double catchUpMax = FMath::Clamp(static_cast<double>(ResolvedSettings.RecoveryCatchUpSpeed), 1.0, 3.0);

    const bool bClusterSync = bEnabled && IsSharedFootprintsEnabled()
        && ResolvedSettings.AllowClusterOverlap && FootprintTracks.Num() == Legs.Num()
        && previousSteps.Num() == Legs.Num() && WalkWeight > 0.5;
    if (bClusterSync == false)
    {
        ClusterReleases.Reset();
    }
    else
    {
        for (auto it = ClusterReleases.CreateIterator(); it; ++it)
        {
            if (FootprintTime - it.Value().LastSeenTime > 4.0) it.RemoveCurrent();
        }
    }

    struct FCandidate
    {
        int32 Index = INDEX_NONE;
        double Urgency = 0.0;
        bool bUrgent = false;
        bool bRear = false;
    };
    TArray<FCandidate> candidates;
    TArray<uint8> supports;
    supports.SetNumZeroed(Legs.Num());
    int32 supportCount = 0;

    auto ApplyOverride = [&](int32 index)
    {
        FFootPlantState& plant = FootPlants[index];
        FOrganicStep& step = RuntimeSteps[index];
        step.Serial = plant.AdaptiveSerial;
        SampleOrganicStep(step, index);
        step.PreviousStride = plant.AdaptivePreviousStride;
        step.Swing = plant.AdaptiveSwing;
        step.Phase = plant.AdaptivePhase;
        step.Rate = step.Phase < step.Swing ? plant.AdaptiveSwingRate : plant.AdaptiveRate;
        step.HoverFraction = 0.0;
    };
    auto ChooseSwingRate = [&](double baseRate, double swing, double factor)
    {
        // Preserve a usable airborne interval even at the maximum cadence.
        const double maxRate = swing / FMath::Max(1.e-6, EffectiveWalkFrequency*0.055);
        return ResolvedSettings.AdaptiveSwingDuration
            ? FMath::Max(baseRate, FMath::Min(baseRate*factor, maxRate)) : baseRate;
    };
    auto StartOverride = [&](int32 index, uint32 serial)
    {
        FFootPlantState& plant = FootPlants[index];
        const FOrganicStep& step = RuntimeSteps[index];
        const double oldT = FMath::Clamp((step.Phase - step.Swing)/FMath::Max(0.01, 1.0 - step.Swing), 0.0, 1.0);
        // Preserve the previous stance's FK seed at the early release point.
        plant.AdaptiveStartSweep = (1.0 - 2.0*oldT)*step.Stride;
        plant.AdaptiveStartPush = SmoothRange(0.45, 1.0, oldT);
        plant.AdaptivePreviousStride = step.Stride;
        plant.AdaptiveSerial = serial;
        plant.AdaptivePhase = 0.0;
        plant.AdaptiveSwing = step.Swing;
        plant.AdaptiveRate = step.Rate;
        plant.SwingCatchUpFactor = RearRecoveryFactor(plant.RearLagRatio, rearLimit, catchUpMax);
        plant.AdaptiveSwingRate = ChooseSwingRate(plant.AdaptiveRate, plant.AdaptiveSwing, plant.SwingCatchUpFactor);
        plant.bCatchUpCycleValid = true;
        plant.CatchUpSerial = serial;
        plant.SwingForwardProgress = 0.0;
        plant.AdaptiveStanceAge = 0.0;
        plant.bAdaptiveCycle = true;
        plant.bHasSwingPlan = false;
        plant.bHasSwingGround = false;
        plant.StanceElapsed = 0.0;
        ApplyOverride(index);
    };

    for (int32 index = 0; index < Legs.Num(); ++index)
    {
        FFootPlantState& plant = FootPlants[index];
        const FVector hipWorld = meshWorld.TransformPosition(HipPositions[index]);
        FVector hipVelocity = FVector::ZeroVector;
        if (plant.bHasPreviousHip && dt > UE_SMALL_NUMBER)
        {
            hipVelocity = (hipWorld - plant.PreviousHipWorld)/dt;
            // A teleport is not a gait velocity. Still allow the physical
            // overreach check below to release an impossible contact.
            const double maxSpeed = FMath::Max(300.0, static_cast<double>(EffectiveMoveSpeed)*3.0);
            hipVelocity = hipVelocity.GetClampedToMaxSize(maxSpeed);
        }
        // First-order estimate of the current reacted hip using the previous
        // bob/roll displacement. Reach belongs to component geometry.
        const FVector reactedHipWorld = hipWorld + plant.PreviousHipReaction;
        plant.PreviousHipWorld = hipWorld;
        plant.bHasPreviousHip = true;
        plant.StanceElapsed = plant.bIsAnchorLocked ? plant.StanceElapsed + dt : 0.0;

        if (plant.bIsParticipationResting)
        {
            if (previousSteps.IsValidIndex(index)) RuntimeSteps[index] = previousSteps[index];
            plant.bAdaptiveCycle = false;
            plant.bIsClusterHolding = false;
            plant.bCatchUpCycleValid = false;
            plant.SwingCatchUpFactor = 1.0;
            plant.RearLagRatio = 0.0;
            continue;
        }
        if (bEnabled == false)
        {
            plant.bAdaptiveCycle = false;
            plant.bIsClusterHolding = false;
            plant.bParticipationWakePending = false;
            plant.bCatchUpCycleValid = false;
            plant.SwingCatchUpFactor = 1.0;
            plant.RearLagRatio = 0.0;
            plant.RecoveryTravelDirectionCS = FVector::ZeroVector;
            plant.RecoveryLocalSpeed = 0.0;
            continue;
        }

        // Use measured per-segment travel, not an assumed skeleton axis.
        // Project out vertical wave/bob motion; a local tangent is the fallback
        // for the first frame or a temporarily stationary segment.
        const FVector up = meshWorld.InverseTransformVectorNoScale(FVector::UpVector).GetSafeNormal();
        const FVector motionCS = meshWorld.InverseTransformVector(hipVelocity);
        FVector tangent = FVector::ZeroVector;
        const FKMSegmentLegRuntime& leg = Legs[index];
        if (BodyPositions.IsValidIndex(leg.Neighbors[0]))
            tangent += BodyPositions[leg.Neighbors[0]] - BodyPositions[index];
        if (BodyPositions.IsValidIndex(leg.Neighbors[1]))
            tangent += BodyPositions[index] - BodyPositions[leg.Neighbors[1]];
        const FVector travelDir = SafePlaneDirection(motionCS, up, tangent);
        plant.RecoveryTravelDirectionCS = travelDir;
        plant.RecoveryLocalSpeed = FMath::Max(0.0, FVector::DotProduct(motionCS, travelDir));
        const FVector currentHip = meshWorld.InverseTransformPosition(reactedHipWorld);
        const FVector predictedHip = meshWorld.InverseTransformPosition(reactedHipWorld + hipVelocity*prediction);
        const FVector foot = meshWorld.InverseTransformPosition(plant.bIsAnchorLocked ? plant.Anchor : plant.LastActualFootWorld);
        const bool bHasReachData = plant.bHasActualFoot && plant.LastPhysicalReach > UE_SMALL_NUMBER;
        plant.RearLagRatio = bHasReachData
            ? FVector::DotProduct(currentHip - foot, travelDir)/plant.LastPhysicalReach : 0.0;
        const double predictedRear = bHasReachData
            ? FVector::DotProduct(predictedHip - foot, travelDir)/plant.LastPhysicalReach : 0.0;
        DebugMaxRearLag = FMath::Max(DebugMaxRearLag, plant.RearLagRatio);

        const FOrganicStep& nominal = OrganicSteps[index];
        if (plant.bParticipationWakePending)
        {
            plant.bParticipationWakePending = false;
            // Start a full recovery from the actual airborne endpoint.
            // A sleeping leg may have missed several master cycles, so use
            // the current serial rather than replaying every missed swing.
            uint32 serial = nominal.Serial;
            if (previousSteps.IsValidIndex(index)
                && static_cast<int32>(serial - previousSteps[index].Serial) <= 0)
                serial = previousSteps[index].Serial + 1u;
            StartOverride(index, serial);
            continue;
        }

        // Inspect the last confirmed stance before the nominal clock is
        // allowed to enter swing. Use the same geometric emergency rules as
        // V3.22; a cluster must never force a foot beyond its reach.
        bool bHandledCluster = false;
        if (bClusterSync && bHasReachData && plant.bIsAnchorLocked
            && previousSteps[index].Phase >= previousSteps[index].Swing)
        {
            const FFootprintTrack& track = FootprintTracks[index];
            const FFootprint& contact = track.Contact;
            if (track.bHasContact && contact.ClusterId != 0 && contact.ClusterSize > 1
                && previousSteps[index].Serial == track.Cycle)
            {
                int32 expected = 0;
                int32 confirmed = 0;
                const int32 firstPair = contact.OriginPair;
                const int32 span = FMath::Min(contact.ClusterSize, FMath::Clamp(ResolvedSettings.SharedFootprintLegCount, 2, 6));
                for (int32 other = 0; other < Legs.Num(); ++other)
                {
                    const FKMSegmentLegRuntime& member = Legs[other];
                    if (member.bLeft != leg.bLeft || member.PairIndex < contact.OriginPair
                        || member.PairIndex >= contact.OriginPair + span || FootPlants[other].bIsParticipationResting) continue;
                    ++expected;
                    const FFootprintTrack& memberTrack = FootprintTracks[other];
                    if (memberTrack.bHasContact && memberTrack.Contact.ClusterId == contact.ClusterId
                        && FootPlants[other].bIsAnchorLocked) ++confirmed;
                }
                if (expected >= 2)
                {
                    const double currentRatio = FVector::Dist(currentHip, foot)/plant.LastPhysicalReach;
                    const double predictedRatio = FVector::Dist(predictedHip, foot)/plant.LastPhysicalReach;
                    const double trendRatio = FVector::Dist(meshWorld.InverseTransformPosition(reactedHipWorld
                        + hipVelocity*FMath::Max(prediction, dt)), foot)/plant.LastPhysicalReach;
                    bool bReachUrgent = false, bRearUrgent = false;
                    const bool bReachRequest = IsAdaptiveReleaseCandidate(currentRatio, predictedRatio, trendRatio, threshold, bReachUrgent);
                    const bool bRearRequest = IsRearReleaseCandidate(plant.RearLagRatio, predictedRear, rearLimit,
                        ResolvedSettings.EmergencyRearRelease, bRearUrgent);
                    const bool bUrgent = bReachUrgent || bRearUrgent;
                    const bool bClockRequest = static_cast<int32>(nominal.Serial - previousSteps[index].Serial) > 0
                        && (plant.bAdaptiveCycle == false || plant.StanceElapsed >= minimumStance || plant.AdaptiveStanceAge > 0.35);
                    const bool bRequested = plant.bIsClusterHolding || bClockRequest || bUrgent
                        || ((bReachRequest || bRearRequest) && plant.StanceElapsed >= minimumStance);
                    FClusterReleaseState& gate = ClusterReleases.FindOrAdd(contact.ClusterId);
                    gate.LastSeenTime = FootprintTime;
                    // A follower arriving after the old group's release began
                    // gets its own normal stance, not an instantaneous lift.
                    const bool bLateContact = gate.ReleaseTime >= 0.0 && contact.Time > gate.ReleaseTime + 1.e-6;
                    const EClusterReleaseAction action = bLateContact ? EClusterReleaseAction::None
                        : EvaluateClusterRelease(FootprintTime, gate.FirstRequestTime, gate.ReleaseTime, gate.LastReleaseTime,
                            bRequested, bUrgent, plant.StanceElapsed >= minimumStance,
                            confirmed, expected, leg.PairIndex - firstPair, EffectiveWalkFrequency);
                    if (action == EClusterReleaseAction::Hold)
                    {
                        // Keep exactly the previous serial and stance pose.
                        // PrepareFootprintCycles will preserve its contact.
                        RuntimeSteps[index] = previousSteps[index];
                        plant.bIsClusterHolding = true;
                        supports[index] = 1;
                        ++supportCount;
                        ++DebugClusterWaiting;
                        DebugMaxStanceReach = FMath::Max(DebugMaxStanceReach, currentRatio);
                        continue;
                    }
                    if (action == EClusterReleaseAction::Release)
                    {
                        RuntimeSteps[index] = previousSteps[index];
                        plant.bIsClusterHolding = false;
                        StartOverride(index, previousSteps[index].Serial + 1u);
                        ++DebugClusterReleased;
                        ++DebugAdaptiveReleased;
                        if (bRearRequest) ++DebugRearReleased;
                        if (bUrgent)
                        {
                            ++DebugClusterEmergency;
                            ++DebugAdaptiveEmergency;
                        }
                        continue;
                    }
                    bHandledCluster = true;
                }
            }
        }
        // A reset, mode change or lost history may dissolve a held group.
        // Resume from the held stance rather than jumping into mid-swing.
        if (plant.bIsClusterHolding && bHandledCluster == false)
        {
            plant.bIsClusterHolding = false;
            if (plant.bIsAnchorLocked && previousSteps.IsValidIndex(index))
            {
                RuntimeSteps[index] = previousSteps[index];
                StartOverride(index, previousSteps[index].Serial + 1u);
                continue;
            }
        }
        if (plant.bAdaptiveCycle)
        {
            const double gap = RelativeCyclePhase(plant.AdaptiveSerial, plant.AdaptivePhase, nominal.Serial, nominal.Phase);
            const bool bWasSwing = plant.AdaptivePhase < plant.AdaptiveSwing;
            plant.AdaptivePhase = AdvanceAdaptivePhase(plant.AdaptivePhase, plant.AdaptiveSwing,
                dt*EffectiveWalkFrequency*(bWasSwing ? plant.AdaptiveSwingRate : plant.AdaptiveRate), gap);
            if (plant.AdaptivePhase >= plant.AdaptiveSwing)
            {
                plant.AdaptiveStanceAge = bWasSwing ? 0.0 : plant.AdaptiveStanceAge + dt;
                const double newGap = RelativeCyclePhase(plant.AdaptiveSerial, plant.AdaptivePhase, nominal.Serial, nominal.Phase);
                const bool bNominalStance = nominal.Phase >= nominal.Swing;
                // Rejoin only with both phases in stance. Never re-enter a
                // nominal swing while the early swing is still in flight.
                if (plant.AdaptiveSerial == nominal.Serial && bNominalStance
                    && FMath::Abs(newGap) <= 0.025
                    && (plant.bIsAnchorLocked || plant.AdaptiveStanceAge > 0.35))
                {
                    plant.bAdaptiveCycle = false;
                }
                else if (static_cast<int32>(nominal.Serial - plant.AdaptiveSerial) > 0
                    && (plant.StanceElapsed >= minimumStance || plant.AdaptiveStanceAge > 0.35))
                {
                    // Nominal clock crossed the next cycle before resync.
                    // Start at zero instead of jumping into a partial swing.
                    ApplyOverride(index);
                    StartOverride(index, nominal.Serial);
                }
            }
            if (plant.bAdaptiveCycle)
            {
                ApplyOverride(index);
            }
        }
        const FOrganicStep& step = RuntimeSteps[index];
        if (step.Phase < step.Swing)
        {
            if (plant.bCatchUpCycleValid == false || plant.CatchUpSerial != step.Serial)
            {
                plant.bCatchUpCycleValid = true;
                plant.CatchUpSerial = step.Serial;
                plant.SwingCatchUpFactor = RearRecoveryFactor(plant.RearLagRatio, rearLimit, catchUpMax);
                plant.SwingForwardProgress = 0.0;
            }
            // A nominal swing can be promoted early without restarting
            // its trajectory or changing its world-space swing start.
            // Do not accelerate after the destination has been committed.
            if (plant.bAdaptiveCycle == false && ResolvedSettings.AdaptiveSwingDuration
                && bHasReachData && plant.RearLagRatio >= rearLimit*0.65
                && step.Phase/step.Swing < 0.35)
            {
                plant.bAdaptiveCycle = true;
                plant.AdaptiveSerial = step.Serial;
                plant.AdaptivePhase = step.Phase;
                plant.AdaptiveSwing = step.Swing;
                plant.AdaptiveRate = step.Rate;
                plant.AdaptiveSwingRate = ChooseSwingRate(step.Rate, step.Swing,
                    RearRecoveryFactor(plant.RearLagRatio, rearLimit, catchUpMax));
                plant.AdaptiveStanceAge = 0.0;
                plant.AdaptivePreviousStride = step.PreviousStride;
                plant.AdaptiveStartSweep = -step.PreviousStride;
                plant.AdaptiveStartPush = 1.0;
                ApplyOverride(index);
            }
            if (plant.SwingCatchUpFactor > 1.001 || (plant.bAdaptiveCycle && plant.AdaptiveSwingRate > plant.AdaptiveRate + 1.e-4))
                ++DebugCatchUpSwings;
            continue;
        }
        // A landing that has not locked yet may also be abandoned if it
        // ends up far behind. Never count a blending foot as real support.
        if (bHasReachData == false || (plant.bIsAnchorLocked == false && plant.bIsLanding == false))
            continue;
        if (plant.bIsAnchorLocked)
        {
            supports[index] = 1;
            ++supportCount;
        }
        const FVector anchor = foot;
        const double currentRatio = FVector::Dist(currentHip, anchor)/plant.LastPhysicalReach;
        // Even if configured prediction is zero, measure the direction of
        // extension over one evaluation step for a meaningful release test.
        const double trendRatio = FVector::Dist(meshWorld.InverseTransformPosition(reactedHipWorld
            + hipVelocity*FMath::Max(prediction, dt)), anchor)/plant.LastPhysicalReach;
        const double predictedRatio = FVector::Dist(predictedHip, anchor)/plant.LastPhysicalReach;
        DebugMaxStanceReach = FMath::Max(DebugMaxStanceReach, currentRatio);
        bool bUrgent = false;
        bool bRearUrgent = false;
        const bool bReachCandidate = IsAdaptiveReleaseCandidate(currentRatio,
            predictedRatio, trendRatio, threshold, bUrgent);
        const bool bRearCandidate = IsRearReleaseCandidate(plant.RearLagRatio, predictedRear, rearLimit,
            ResolvedSettings.EmergencyRearRelease, bRearUrgent);
        bUrgent |= bRearUrgent;
        if ((bReachCandidate && plant.bIsAnchorLocked) || (bRearCandidate && (plant.bIsAnchorLocked || bRearUrgent)))
        {
            if (plant.StanceElapsed < minimumStance && bUrgent == false)
            {
                ++DebugAdaptiveDeferred;
                continue;
            }
            FCandidate& candidate = candidates.AddDefaulted_GetRef();
            candidate.Index = index;
            candidate.Urgency = FMath::Max(FMath::Max(currentRatio, predictedRatio),
                FMath::Max(plant.RearLagRatio, predictedRear)/rearLimit);
            candidate.bUrgent = bUrgent;
            candidate.bRear = bRearCandidate;
        }
    }

    // Prioritize the most extended legs, with a deterministic tie-break.
    // A snapshot of previous solved contacts avoids order-dependent decisions.
    candidates.Sort([](const FCandidate& a, const FCandidate& b)
    {
        if (a.bUrgent != b.bUrgent) return a.bUrgent;
        if (a.Urgency != b.Urgency) return a.Urgency > b.Urgency;
        return a.Index < b.Index;
    });
    const int32 supportFloor = FMath::Min(3, Legs.Num());
    for (const FCandidate& candidate : candidates)
    {
        const int32 index = candidate.Index;
        const FKMSegmentLegRuntime& leg = Legs[index];
        bool bHasNearbySupport = false;
        const int32 neighbors[3] = {leg.Opposite, leg.Neighbors[0], leg.Neighbors[1]};
        for (const int32 neighbor : neighbors)
        {
            bHasNearbySupport |= supports.IsValidIndex(neighbor) && supports[neighbor] != 0;
        }
        if (candidate.bUrgent == false && (supportCount <= supportFloor || bHasNearbySupport == false))
        {
            ++DebugAdaptiveDeferred;
            continue;
        }
        // Only decrement support for an actually anchored leg.
        if (supports[index]) --supportCount;
        supports[index] = 0;
        StartOverride(index, RuntimeSteps[index].Serial + 1u);
        ++DebugAdaptiveReleased;
        if (candidate.bRear) ++DebugRearReleased;
        if (candidate.bUrgent) ++DebugAdaptiveEmergency;
    }
    for (const FFootPlantState& plant : FootPlants)
    {
        DebugAdaptiveActive += plant.bAdaptiveCycle ? 1 : 0;
    }
}

void FKMAnimNode_SegmentLeg::SolveLegs(FComponentSpacePoseContext& Output, const FTransform& MeshWorld, const TArray<FTransform>& OriginalBody, const TArray<FTransform>& AdjustedBody, TArray<FBoneTransform>& OutBoneTransforms)
{
    auto GetAdjusted = [&](FCompactPoseBoneIndex Bone, FCompactPoseBoneIndex BodyBone)
    {
        const FTransform Original = Output.Pose.GetComponentSpaceTransform(Bone);
        const int32 Index = TerrainBones.IndexOfByKey(BodyBone);
        if (Index == INDEX_NONE || (bIsSurfacePathApplied == false
            && (!ResolvedSettings.EnableSpineGroundAdaptation || (ValidSpineHits==0 && !SpineHeightValid.Contains(1))))) return Original;
        if (Bone == BodyBone) return AdjustedBody[Index];
        // Body adaptation is rigid (translation + rotation). Transport the
        // leg without decomposing a possibly reflected relative transform.
        const FTransform& Before = OriginalBody[Index];
        const FTransform& After = AdjustedBody[Index];
        const FQuat Delta = (After.GetRotation() * Before.GetRotation().Inverse()).GetNormalized();
        FTransform Result = Original;
        Result.SetTranslation(After.GetTranslation() + Delta.RotateVector(Original.GetTranslation() - Before.GetTranslation()));
        Result.SetRotation((Delta * Original.GetRotation()).GetNormalized());
        return Result;
    };
    // Geometry is already scaled by the engine root pass. This multiplier
    // is used only for gait distances, never for bone transforms.
    NegativeScaleBones = 0;
    ScaleHandednessMismatch = 0;
    DebugRequestedTravel = DebugAppliedTravel = DebugLiftHeight = DebugIKError = 0.0;
    if (FootPlants.Num() != Legs.Num() || PreviousGaitPreset != Preset || bPreviousTestWalking != EnableTestWalking)
    {
        FootPlants.Init(FFootPlantState(), Legs.Num());
        FootHeights.Init(0.0, Legs.Num());
        FootHeightValid.Init(0, Legs.Num());
        ParticipationLowSupportTime = 0.0;
        ResetFootprints();
        BodyReactions.Reset();
        PreviousGaitPreset = Preset;
        bPreviousTestWalking = EnableTestWalking;
    }
    DebugPlantedFeet = 0;
    DebugFootLockReleased = 0;
    DebugFootLockError = 0.0;
    DebugGroundIKFeet = 0;
    DebugGroundIKAlpha = 0.0;
    DebugSeparatedPairs = 0;
    DebugRemainingOverlap = 0.0;
    // Virtual-speed preview stays the V3.26 procedural reference. Real
    // movement and idle use the world lock when the user enables it.
    const bool bUseFootLock = ResolvedSettings.EnableFootGroundIK && ResolvedSettings.EnableFootLock
        && EnableTestWalking == false;
    if (bUseFootLock == false)
    {
        for (FFootPlantState& plant : FootPlants)
        {
            plant.bIsAnchorLocked = false;
            plant.bIsLockReleaseActive = false;
            plant.AnchorMissTime = 0.0;
            if (ResolvedSettings.EnableFootGroundIK == false)
            {
                plant.bGroundReachable = false;
                plant.GroundIKAlpha = 0.0;
            }
        }
    }
    const bool bDynamic = IsDynamicParticipationEnabled();
    struct FPendingLeg
    {
        TArray<FTransform, TInlineAllocator<8>> Solved;
        FVector Tip = FVector::ZeroVector;
        FVector Target = FVector::ZeroVector;
        FVector InitialTarget = FVector::ZeroVector;
        double Reach = 0.0;
        double MinReach = 0.0;
        FVector Up = FVector::UpVector;
        FVector Forward = FVector::ZeroVector;
        double JointCorridor = 0.0;
        bool bSolve = false;
        double GroundIKAlpha = 0.0;
        bool bSwing = false;
        bool bResting = false;
        // As the first recovery lifts, restore the normal neighbor gap
        // gradually instead of forcing the clustered target apart at toe-off.
        double HandoffSeparationAlpha = 1.0;
        bool bLocked = false;
        bool bLockCandidate = false;
        double Support = 0.0;
        double Impact = 0.0;
        double LiftCapacity = 0.0;
        double Contact = 0.0;
        int32 RootOutput = INDEX_NONE;
    };
    TArray<FPendingLeg> Pending;
    Pending.SetNum(Legs.Num());
    // Read corrected hips before emitting leg transforms.
    for (int32 I = 0; I < Legs.Num(); ++I)
    {
        const FKMSegmentLegRuntime& Leg = Legs[I];
        const FVector Hip = GetAdjusted(Leg.Bones[1],Leg.Body).GetTranslation();
        HipPositions[I] = Hip;
        BodyPositions[I] = GetAdjusted(Leg.Body,Leg.Body).GetTranslation();
    }
    // Participation pauses only the rendered pose; OrganicSteps never stop or accelerate.
    UpdateLegParticipation();

    // V3.31: cluster already captured rest poses, not gait phases or contacts.
    // Work from the unmodified held pose every frame to avoid cumulative drift.
    DebugRestClusterPairs = 0;
    DebugRestClusterTriples = 0;
    {
        const int32 count = Legs.Num();
        const double strength = FMath::Clamp(static_cast<double>(ResolvedSettings.RestClusterStrength), 0.0, 1.0);
        const bool bClusterEnabled = bDynamic && ResolvedSettings.bIsRestClusteringEnabled
            && strength > UE_SMALL_NUMBER;
        const bool bTimedRelease = bClusterEnabled && IsRestClusterTimedReleaseEnabled();
        const bool bRestHandoff = bTimedRelease && IsRestHandoffEnabled();
        // Honor the user's maximum even if it is below the current minimum.
        const double holdMax = FMath::Clamp(static_cast<double>(ResolvedSettings.RestClusterHoldMaxTime), 0.0, 0.50);
        const double holdMin = FMath::Clamp(static_cast<double>(ResolvedSettings.RestClusterHoldMinTime), 0.0, holdMax);
        const double releaseInterval = FMath::Clamp(static_cast<double>(ResolvedSettings.RestClusterReleaseInterval), 0.0, 0.20);
        const double releaseBlendTime = FMath::Clamp(static_cast<double>(ResolvedSettings.RestClusterReleaseBlendTime), 0.01, 0.20);
        const double spacingRatio = FMath::Clamp(static_cast<double>(ResolvedSettings.RestClusterSpacingRatio), 0.10, 1.0);
        const double blendTime = FMath::Clamp(static_cast<double>(ResolvedSettings.RestClusterBlendTime), 0.03, 0.30);
        const double blend = 1.0 - FMath::Exp(-3.0*FMath::Clamp(TerrainDt, 0.0, 0.25)/blendTime);
        TArray<FVector, TInlineAllocator<32>> desiredOffsets;
        desiredOffsets.Init(FVector::ZeroVector, count);

        // Snapshot group IDs before creating episodes. A released member
        // cannot merge with a newly resting neighbor or re-arm its own timer.
        // Keep the original episode connected for its unreleased members.
        TArray<uint64, TInlineAllocator<32>> releaseGroups;
        if (bTimedRelease == true)
        {
            releaseGroups.SetNum(count);
            for (int32 index = 0; index < count; ++index)
            {
                releaseGroups[index] = FootPlants[index].RestClusterReleaseGroupId;
            }
        }

        auto IsClusterResting = [&](int32 index)
        {
            return FootPlants.IsValidIndex(index)
                && FootPlants[index].bIsParticipationResting == true
                && FootPlants[index].bParticipationStartValid == true;
        };
        auto CanClusterNeighbors = [&](int32 front, int32 rear)
        {
            if (IsClusterResting(front) == false || IsClusterResting(rear) == false
                || Legs[front].Neighbors[1] != rear) return false;
            if (bTimedRelease == true && releaseGroups[front] != releaseGroups[rear])
            {
                return false;
            }
            const double refGap = Legs[front].RefGap[1];
            // On compressed inner turns let the original fold/IK own the pose.
            return refGap <= UE_SMALL_NUMBER
                || FVector::Dist(HipPositions[front], HipPositions[rear]) >= refGap*0.72;
        };

        if (bClusterEnabled == true)
        {
            for (int32 first = 0; first < count; ++first)
            {
                if (IsClusterResting(first) == false
                    || CanClusterNeighbors(Legs[first].Neighbors[0], first) == true) continue;
                TArray<int32, TInlineAllocator<8>> run;
                run.Add(first);
                for (int32 next = Legs[first].Neighbors[1];
                    run.Num() < count && CanClusterNeighbors(run.Last(), next) == true;
                    next = Legs[next].Neighbors[1])
                {
                    run.Add(next);
                }
                // A singleton remains untouched. Split longer runs into groups
                // of two/three, never bridge across an active or waking leg.
                for (int32 start = 0; start + 1 < run.Num();)
                {
                    const int32 remaining = run.Num() - start;
                    const int32 groupSize = remaining == 4 ? 2 : FMath::Min(remaining, 3);
                    const int32 groupFirst = run[start];
                    const int32 groupLast = run[start + groupSize - 1];
                    const FVector firstHip = MeshWorld.TransformPosition(HipPositions[groupFirst]);
                    FVector axis = firstHip - MeshWorld.TransformPosition(HipPositions[groupLast]);
                    axis.Z = 0.0;
                    const double chord = axis.Size();
                    if (chord <= UE_SMALL_NUMBER)
                    {
                        start += groupSize;
                        continue;
                    }
                    axis /= chord;
                    double arc = 0.0;
                    for (int32 k = 1; k < groupSize; ++k)
                    {
                        FVector gap = MeshWorld.TransformVector(HipPositions[run[start+k-1]] - HipPositions[run[start+k]]);
                        gap.Z = 0.0;
                        arc += gap.Size();
                    }
                    // Avoid pulling a group across a sharp bend in the body.
                    if (arc <= UE_SMALL_NUMBER || chord < arc*0.80)
                    {
                        start += groupSize;
                        continue;
                    }
                    const double hipGap = chord/static_cast<double>(groupSize - 1);
                    const double spacing = hipGap*spacingRatio;
                    double projections[3] = {};
                    double center = 0.0;
                    double low = TNumericLimits<double>::Max();
                    double high = -TNumericLimits<double>::Max();
                    for (int32 k = 0; k < groupSize; ++k)
                    {
                        const int32 index = run[start+k];
                        const FTransform body = GetAdjusted(Legs[index].Body, Legs[index].Body);
                        const FVector held = MeshWorld.TransformPosition(body.TransformPosition(FootPlants[index].ParticipationStartBodyLocal));
                        projections[k] = FVector::DotProduct(held-firstHip, axis);
                        center += projections[k];
                        low = FMath::Min(low, projections[k]);
                        high = FMath::Max(high, projections[k]);
                    }
                    center /= static_cast<double>(groupSize);
                    // Already packed legs keep their pose. Existing neighbor
                    // separation still owns the minimum safe endpoint order.
                    if (high-low > spacing*static_cast<double>(groupSize - 1))
                    {
                        for (int32 k = 0; k < groupSize; ++k)
                        {
                            const int32 index = run[start+k];
                            const double slot = center + (0.5*static_cast<double>(groupSize - 1)-static_cast<double>(k))*spacing;
                            const double shift = FMath::Clamp((slot-projections[k])*strength, -hipGap, hipGap);
                            const FTransform body = GetAdjusted(Legs[index].Body, Legs[index].Body);
                            desiredOffsets[index] = body.InverseTransformVector(MeshWorld.InverseTransformVector(axis*shift));
                        }
                    }
                    if (bTimedRelease == true)
                    {
                        bool bNewEpisode = true;
                        for (int32 k = 0; k < groupSize; ++k)
                        {
                            if (FootPlants[run[start+k]].RestClusterReleaseGroupId != 0)
                            {
                                bNewEpisode = false;
                                break;
                            }
                        }
                        if (bNewEpisode == true)
                        {
                            // Sample once per group. The visual clock starts
                            // now, not after the formation blend or toe-off.
                            const uint64 groupId = NextRestClusterReleaseGroupId++;
                            const FKMSegmentLegRuntime& lead = Legs[groupFirst];
                            const double noise = HeavyCycleNoise(lead.PairIndex, static_cast<uint32>(groupId),
                                lead.bLeft ? 70u : 71u);
                            const double hold = FMath::Lerp(holdMin, holdMax, 0.5+0.5*noise);
                            for (int32 k = 0; k < groupSize; ++k)
                            {
                                FFootPlantState& member = FootPlants[run[start+k]];
                                const int32 releaseOrder = (groupId & 1u) != 0 ? k : groupSize-1-k;
                                member.RestClusterReleaseGroupId = groupId;
                                member.RestClusterReleaseDelay = hold;
                                member.bIsRestClusterReleaseStarted = false;
                                member.RestClusterPoseReleaseRemaining = hold+releaseInterval*static_cast<double>(releaseOrder);
                                member.bIsRestClusterPoseReleaseStarted = false;
                                member.RestClusterPoseReleaseStartOffsetBodyLocal = FVector::ZeroVector;
                            }
                        }
                    }
                    if (groupSize == 2) ++DebugRestClusterPairs;
                    else ++DebugRestClusterTriples;
                    start += groupSize;
                }
            }
        }
        DebugRestClusterReleasePending = 0;
        DebugRestClusterPoseHolding = DebugRestClusterPoseReleasing = DebugRestClusterPoseReleased = 0;
        for (int32 index = 0; index < count; ++index)
        {
            FFootPlantState& plant = FootPlants[index];
            if (IsClusterResting(index) == true)
            {
                if (bTimedRelease == true && plant.RestClusterReleaseGroupId != 0)
                {
                    ++DebugRestClusterReleasePending;
                    if (bRestHandoff == true && plant.bIsRestClusterReleaseStarted == true)
                    {
                        // Keep remaining members' clustered stance until
                        // their actual wake; do not slide the pose apart.
                        bool bCompressed = false;
                        for (int32 slot = 0; slot < 2; ++slot)
                        {
                            const int32 neighbor = Legs[index].Neighbors[slot];
                            if (HipPositions.IsValidIndex(neighbor) && Legs[index].RefGap[slot] > UE_SMALL_NUMBER
                                && FVector::Dist(HipPositions[index], HipPositions[neighbor]) < Legs[index].RefGap[slot]*0.72)
                            {
                                bCompressed = true;
                                break;
                            }
                        }
                        if (bCompressed == false)
                        {
                            ++DebugRestClusterPoseHolding;
                            continue;
                        }
                        // In a compressed turn, retain the original fold/
                        // separation safety by blending the offset away.
                    }
                    if (bRestHandoff == false && plant.RestClusterPoseReleaseRemaining <= UE_SMALL_NUMBER)
                    {
                        // Release the additional clustering offset immediately,
                        // without waiting for any participation/gait condition.
                        // Capture once and reach exact zero in finite time.
                        if (plant.bIsRestClusterPoseReleaseStarted == false)
                        {
                            plant.bIsRestClusterPoseReleaseStarted = true;
                            plant.RestClusterPoseReleaseStartOffsetBodyLocal = plant.RestClusterOffsetBodyLocal;
                        }
                        const double elapsed = FMath::Max(0.0, -plant.RestClusterPoseReleaseRemaining);
                        const double progress = FMath::Clamp(elapsed/releaseBlendTime, 0.0, 1.0);
                        if (elapsed+UE_SMALL_NUMBER >= releaseBlendTime)
                        {
                            plant.RestClusterOffsetBodyLocal = FVector::ZeroVector;
                            // Latch completion; even editing the blend duration
                            // during this rest must not resurrect the old offset.
                            plant.RestClusterPoseReleaseRemaining = -1.0;
                            ++DebugRestClusterPoseReleased;
                        }
                        else
                        {
                            plant.RestClusterOffsetBodyLocal =
                                plant.RestClusterPoseReleaseStartOffsetBodyLocal*(1.0-Smoother01(progress));
                            ++DebugRestClusterPoseReleasing;
                        }
                        // A finished visual episode stays finished until this
                        // leg leaves participation rest, even if still adjacent.
                        continue;
                    }
                    ++DebugRestClusterPoseHolding;
                }
                plant.RestClusterOffsetBodyLocal = FMath::Lerp(plant.RestClusterOffsetBodyLocal, desiredOffsets[index], blend);
            }
            else if (plant.bIsParticipationWaking == false || plant.bParticipationStartValid == false)
            {
                plant.RestClusterOffsetBodyLocal = FVector::ZeroVector;
            }
            // Waking retains its last offset; the original participationAlpha
            // releases the actual held pose continuously into the normal gait.
        }
    }
    DebugAdaptiveReleased = DebugAdaptiveEmergency = DebugAdaptiveDeferred = DebugAdaptiveActive = 0;
    DebugRearReleased = DebugCatchUpSwings = 0;
    DebugMaxStanceReach = DebugMaxRearLag = 0.0;
    const double Start = FMath::Clamp(static_cast<double>(FoldStartRatio), 0.1, 1.0);
    const double Full = FMath::Clamp(static_cast<double>(FoldFullRatio), 0.0, Start - 0.01);
    const double Elevations[4] = {ResolvedSettings.UpperElevation, ResolvedSettings.MiddleElevation, ResolvedSettings.LowerElevation, ResolvedSettings.TipElevation};
    const double FoldSigns[4] = {1.0, -0.65, -0.85, -0.5};
    int32 legBoneCount = 0;
    for (const FKMSegmentLegRuntime& leg : Legs)
    {
        legBoneCount += leg.Bones.Num();
    }
    OutBoneTransforms.Reserve(OutBoneTransforms.Num() + legBoneCount);
    for (int32 I = 0; I < Legs.Num(); ++I)
    {
        const FKMSegmentLegRuntime& Leg = Legs[I];
        double Compression = 0.0;
        {
            for (int32 Slot = 0; Slot < 2; ++Slot)
            {
                const int32 J = Leg.Neighbors[Slot];
                if (J != INDEX_NONE && Leg.RefGap[Slot] > UE_SMALL_NUMBER)
                {
                    const double Ratio = FVector::Dist(HipPositions[I], HipPositions[J]) / Leg.RefGap[Slot];
                    Compression = FMath::Max(Compression, FMath::Clamp((Start - Ratio) / (Start - Full), 0.0, 1.0));
                }
            }
        }
        const double Fold = FMath::Clamp(static_cast<double>(MaxTurnFoldAngle), 0.0, 65.0)
            * Compression * Compression * (3.0 - 2.0 * Compression)
            * FMath::Clamp(static_cast<double>(TurnFoldStrength), 0.0, 1.0);
        const FTransform Body = GetAdjusted(Leg.Body,Leg.Body);
        const FVector Up = Body.TransformVectorNoScale(Leg.UpBodyLocal).GetSafeNormal();
        // Reference outward axis supplies mirrored yaw without relying on FBX bone roll.
        const FVector Outward = SafePlaneDirection(
            Body.TransformVectorNoScale(Leg.PlanarDirectionsBodyLocal[0]), Up, FVector::ForwardVector);
        const double U = Leg.BodyDistanceAlpha;
        const double Seed = Leg.PairIndex * 2.39996323 + (Leg.bLeft ? 0.0 : 1.73);
        const double Organic = GetOrganicStrength(ResolvedSettings);
        FOrganicStep Fallback;
        if (!OrganicSteps.IsValidIndex(I))
        {
            SampleOrganicStep(Fallback,I);
            Fallback.PreviousStride = Fallback.Stride;
            Fallback.Phase = GetLegPhase(Leg, ResolvedSettings, WalkPhase);
            if (IsHeavyCoordinatedTiming() == true)
            {
                UpdateHeavyCoordinatedStep(Fallback, I, true);
            }
            else if (IsHeavyIndependentTiming() == true)
            {
                SampleHeavyTiming(Fallback, I);
                Fallback.Phase = WrapLegPhase(Fallback.Phase + Fallback.PhaseBias);
            }
        }
        const FOrganicStep& Step=OrganicSteps.IsValidIndex(I) ? OrganicSteps[I] : Fallback;
        const double Swing=Step.Swing;
        const double P=Step.Phase;
        // Preserve the gait through the ordinary start/stop weight envelope.
        const bool bRuntimeIdle = WalkWeight <= UE_SMALL_NUMBER;
        const bool bSwing = bRuntimeIdle == false && P < Swing;
        FFootPlantState& plant = FootPlants[I];
        plant.bParticipationHasNominalPhase = true;
        plant.bParticipationWasNominalSwing = bSwing;
        const bool bCaptureRest = plant.bIsParticipationResting && plant.bParticipationStartValid == false;
        const bool bHold = plant.bParticipationStartValid
            && (plant.bIsParticipationResting || plant.bIsParticipationWaking);
        const bool bRestHandoffWake = bHold && plant.bIsRestHandoffWake
            && plant.bIsParticipationWaking && bRuntimeIdle == false;
        const double wakeProgress = bHold
            ? FMath::Clamp(plant.ParticipationAge/FMath::Max(0.01, plant.ParticipationWakeDuration), 0.0, 1.0)
            : 1.0;
        const double wakeLiftScale = FMath::Clamp(static_cast<double>(ResolvedSettings.RestWakeLiftScale), 0.10, 1.50);
        const double wakeLift = bRestHandoffWake ? GetRestHandoffWakeLift(wakeProgress)*wakeLiftScale : 0.0;
        const double participationAlpha = bHold
            ? (plant.bIsParticipationResting ? 0.0
                : (bRestHandoffWake ? GetRestHandoffWakeAlpha(wakeProgress) : Smoother01(wakeProgress)))
            : 1.0;
        const double T = bRuntimeIdle ? 0.5
            : (bSwing ? GetSwingProgress(P/Swing, Step.HoverFraction) : (P-Swing)/(1.0-Swing));
        // Asymmetric release/fold/reach/plant envelopes, zero at contact.
        const bool bCoordinated = IsHeavyCoordinatedTiming();
        const double smoothness = FMath::Clamp(static_cast<double>(ResolvedSettings.RecoverySmoothness), 0.0, 1.0);
        const double toeOff = FMath::Clamp(static_cast<double>(ResolvedSettings.ToeOffFraction), 0.10, 0.45);
        const double riseT = T;
        const double legacyLift = FMath::SmoothStep(0.0,0.30,riseT)*(1.0-FMath::SmoothStep(0.48,1.0,T));
        const double legacyTuck = FMath::SmoothStep(0.0,0.22,riseT)*(1.0-FMath::SmoothStep(0.40,0.92,T));
        // Rise gently from the rear contact, fold after release, extend
        // gradually on approach. The quintic envelopes have zero endpoint
        // velocity and acceleration in normalized swing time.
        const double Lift = bSwing ? (bCoordinated
            ? FMath::Lerp(legacyLift, SmoothRange(0.0, FMath::Min(0.55, toeOff + 0.16), riseT)
                *(1.0 - SmoothRange(0.48, 1.0, T)), smoothness) : legacyLift) : 0.0;
        const double Tuck = bSwing ? (bCoordinated
            ? FMath::Lerp(legacyTuck, SmoothRange(0.0, FMath::Min(0.55, toeOff + 0.12), riseT)
                *(1.0 - SmoothRange(0.48, 1.0, T)), smoothness) : legacyTuck) : 0.0;
        const double ReachPhase = bSwing
            ? (bCoordinated ? PolishedHeavyReach(riseT, Swing, smoothness) : FMath::SmoothStep(0.12,0.92,T))
            : 1.0-T;
        const double push = bCoordinated && bRuntimeIdle == false
            ? FMath::Clamp(static_cast<double>(ResolvedSettings.PushOffStrength), 0.0, 1.0)
                * (bSwing ? (1.0 - SmoothRange(0.0, toeOff, riseT)) : SmoothRange(0.45, 1.0, T))
            : 0.0;
        const double GaitSweep=(2.0*ReachPhase-1.0)*WalkWeight;
        const bool bHeavyShape = Preset == EKMSegmentLegPreset::Heavy;
        // Swing travels from the previous rear endpoint to the new forward
        // endpoint; stance returns to the new rear endpoint. Thus a new
        // stride multiplier never jumps at release or landing.
        const double ShapeSweep = bHeavyShape
            ? (bSwing ? FMath::Lerp(-Step.PreviousStride, Step.Stride, ReachPhase)
                : (2.0*ReachPhase-1.0)*Step.Stride)*WalkWeight
            : GaitSweep;
        // Freeze the gait seed at the selected contact posture; on wake blend
        // toward the unmodified nominal seed without changing phase.
        const double poseSweep = bHold ? FMath::Lerp(plant.ParticipationHoldSweep, ShapeSweep, participationAlpha) : ShapeSweep;
        const double posePush = bHold ? FMath::Lerp(plant.ParticipationHoldPush, push*WalkWeight, participationAlpha) : push*WalkWeight;
        const double poseLift = FMath::Max(Lift*participationAlpha, wakeLift);
        const double poseTuck = FMath::Max(Tuck*participationAlpha, wakeLift*0.50);
        const double ShapeBend = bHeavyShape
            ? Step.Bend * FMath::Lerp(1.0, Step.Height, 0.65) : Step.Bend;
        const double FoldStyle = Preset == EKMSegmentLegPreset::Agile ? 1.0 : Preset == EKMSegmentLegPreset::Heavy ? 0.85 : Preset == EKMSegmentLegPreset::Crawling ? 0.30 : 0.60;
        const double Amplitude = 1.0 + FMath::Sin(2.0 * PI * U + PI * 0.25)
            * FMath::Clamp(Organic * (0.1 / 0.15), 0.0, 0.5);
        const double FoldAlpha = Compression * Compression * (3.0 - 2.0 * Compression);
        // Reduce stride on the compressed side even while walking.
        const double StrideScale = 1.0 - 0.40 * FoldAlpha;
        // Use body centers, not the scaled hip positions, for the radial frame.
            const TArray<FVector>& TangentPositions = BodyPositions;
        FVector Forward = FVector::ZeroVector;
        if (Leg.Neighbors[0] != INDEX_NONE)
        {
            Forward = SafePlaneDirection(TangentPositions[Leg.Neighbors[0]] - TangentPositions[I], Up, FVector::ZeroVector);
        }
        if (Leg.Neighbors[1] != INDEX_NONE)
        {
            const FVector NextForward = SafePlaneDirection(TangentPositions[I] - TangentPositions[Leg.Neighbors[1]], Up, FVector::ZeroVector);
            Forward += NextForward;
        }
        Forward = SafePlaneDirection(Forward, Up, FVector::CrossProduct(Up, Outward) * (Leg.bLeft ? 1.0 : -1.0));
        FVector Lateral = FVector::CrossProduct(Forward, Up).GetSafeNormal();
        if (FVector::DotProduct(Lateral, Outward) < 0.0) Lateral = -Lateral;
        if (Lateral.IsNearlyZero()) Lateral = Outward;
        const int32 jointCount = Leg.Bones.Num() - 1;
        TArray<FTransform, TInlineAllocator<9>> Input;
        Input.SetNum(jointCount + 1);
        for (int32 Joint = 0; Joint <= jointCount; ++Joint)
        {
            Input[Joint] = GetAdjusted(Leg.Bones[Joint],Leg.Body);
            const int32 Handedness = ScaleHandedness(Input[Joint].GetScale3D());
            NegativeScaleBones += Handedness < 0 ? 1 : 0;
            ScaleHandednessMismatch += (Handedness == 0 || Handedness != Leg.ReferenceHandedness[Joint]) ? 1 : 0;
        }
        // Conservative longitudinal envelope: use all segment lengths plus a
        // terminal-length estimate. No collision or mesh-radius claim is made.
        double Reach = 0.0;
        double longestLink = 0.0;
        for (int32 Joint = 1; Joint < jointCount; ++Joint)
        {
            const double length = FVector::Dist(Input[Joint].GetTranslation(), Input[Joint + 1].GetTranslation());
            Reach += length;
            longestLink = FMath::Max(longestLink, length);
        }
        const double terminalLength = FVector::Dist(Input[jointCount - 1].GetTranslation(), Input[jointCount].GetTranslation())
            * FMath::Clamp(static_cast<double>(ResolvedSettings.TipLengthRatio), 0.1, 2.0);
        Reach += terminalLength;
        longestLink = FMath::Max(longestLink, terminalLength);
        double Gap = TNumericLimits<double>::Max();
        for (int32 Slot = 0; Slot < 2; ++Slot)
        {
            const int32 J = Leg.Neighbors[Slot];
            if (J != INDEX_NONE)
            {
                const double Projected = FMath::Abs(FVector::DotProduct(HipPositions[J] - HipPositions[I], Forward));
                Gap = FMath::Min(Gap, Projected);
            }
        }
        const bool bBounded = Gap < TNumericLimits<double>::Max() && Reach > UE_SMALL_NUMBER;
        plant.ParticipationHipGapWorld = bBounded
            ? MeshWorld.TransformVector(Forward*Gap).Size() : 0.0;
        // Keep a soft corridor on straight sections; tighten on compressed turns.
        // This is a heuristic, not a physical leg collision solver.
        const double Coordination = FMath::Clamp(static_cast<double>(ResolvedSettings.SeparationStrength), 0.0, 1.0);
        const double Strength = Coordination * FMath::Lerp(0.25, 0.85, FoldAlpha);
        const double HalfSpace = Gap * 0.5 * (1.0 - FMath::Clamp(static_cast<double>(LegClearanceRatio), 0.0, 0.9))
            * FMath::Clamp(static_cast<double>(StrideLimitRatio), 0.05, 1.0);
        const double MaxYaw = bBounded ? FMath::Asin(FMath::Clamp(HalfSpace / Reach, 0.0, 1.0)) : PI * 0.5;
        FTransform Current = Input[1];
        Current.SetTranslation(HipPositions[I]);
        // Root already carries inherited scale from the scratch pose.
        FPendingLeg& Work = Pending[I];
        Work.RootOutput = OutBoneTransforms.Add(FBoneTransform(Leg.Bones[0], Input[0]));
        TArray<FTransform, TInlineAllocator<8>>& Solved = Work.Solved;
        Solved.SetNum(jointCount);
        Work.Reach = Reach;
        Work.MinReach = FMath::Max(0.0, 2.0*longestLink - Reach);
        Work.Forward = Forward;
        Work.Up = Up;
        Work.JointCorridor = bBounded ? Gap * 0.70 : Reach;
        FVector NeutralTip = HipPositions[I];
        for (int32 Joint = 1; Joint <= jointCount; ++Joint)
        {
            const bool bTerminal = Joint == jointCount;
            // Compute directions from actual input pivots and rotate rigidly.
            // No relative FTransform decomposition, scale inversion, or
            // parent/child scale multiplication is needed for the FK carrier.
            const FQuat InputToCurrent = (Current.GetRotation() * Input[Joint].GetRotation().Inverse()).GetNormalized();
            const FVector InputSegment = bTerminal ? FVector::ZeroVector
                : Input[Joint + 1].GetTranslation() - Input[Joint].GetTranslation();
            const FVector Source = bTerminal
                ? Current.TransformVectorNoScale(Leg.TerminalAxisLocal).GetSafeNormal()
                : InputToCurrent.RotateVector(InputSegment).GetSafeNormal();
            const FVector RefPlanar = SafePlaneDirection(Body.TransformVectorNoScale(Leg.PlanarDirectionsBodyLocal[Joint - 1]), Up, Outward);
            FVector BasePlanar = RefPlanar;
            if (!Lateral.IsNearlyZero() && !Forward.IsNearlyZero())
            {
                const double JointFraction = static_cast<double>(Joint - 1) / static_cast<double>(jointCount - 1);
                const double SweepDegrees = FMath::Clamp(static_cast<double>(ResolvedSettings.BaseSweepAngle), -45.0, 45.0)
                    + FMath::Clamp(static_cast<double>(ResolvedSettings.TipSweepAngle), 0.0, 30.0) * JointFraction;
                const double RearSweep = FMath::DegreesToRadians(SweepDegrees);
                const double RefAngle = FMath::Atan2(FVector::DotProduct(RefPlanar, Forward), FVector::DotProduct(RefPlanar, Lateral));
                const double RadialAlpha = 1.0;
                // Interpolate angles in the body plane, not vectors through zero.
                const double Delta = FMath::UnwindRadians(-RearSweep - RefAngle);
                const double BaseAngle = RefAngle + Delta * RadialAlpha;
                BasePlanar = (Lateral * FMath::Cos(BaseAngle) + Forward * FMath::Sin(BaseAngle)).GetSafeNormal();
            }
            // A proximal swing bias gives the CCD solver a moving knee seed.
            const double JointBias = 1.0 - 0.54 * static_cast<double>(Joint - 1) / static_cast<double>(jointCount - 1);
            FVector Planar = (BasePlanar + Forward * (poseSweep * FoldStyle * JointBias * 0.38)).GetSafeNormal();
            if (bBounded && !Lateral.IsNearlyZero() && !Forward.IsNearlyZero())
            {
                // Limit reference direction as well as walking sweep. This keeps
                // each segment centerline inside its own approximate corridor.
                const double AngleFromSide = FMath::Atan2(FVector::DotProduct(Planar, Forward), FVector::DotProduct(Planar, Lateral));
                const double Limited = FMath::Lerp(AngleFromSide, FMath::Clamp(AngleFromSide, -MaxYaw, MaxYaw), Strength);
                Planar = (Lateral * FMath::Cos(Limited) + Forward * FMath::Sin(Limited)).GetSafeNormal();
            }
            const double NeutralAngle = FMath::DegreesToRadians(FMath::Clamp(SampleLegProfile(Elevations, Joint - 1, jointCount)+Fold*SampleLegProfile(FoldSigns, Joint - 1, jointCount),-85.0,85.0));
            const double SegmentLength = bTerminal ? FVector::Dist(Input[jointCount - 1].GetTranslation(), Input[jointCount].GetTranslation()) * FMath::Clamp(static_cast<double>(ResolvedSettings.TipLengthRatio),0.1,2.0) : InputSegment.Size();
            NeutralTip += (BasePlanar*FMath::Cos(NeutralAngle)+Up*FMath::Sin(NeutralAngle))*SegmentLength;
            const double SwingFold[4] = {32.0, 18.0, -24.0, -12.0};
            const double TuckBias[4] = {8.0, 12.0, -8.0, -8.0};
            // Prefer a less folded seed during late stance and toe-off.
            // IK still owns the physical contact and all link lengths.
            const double PushBias[4] = {-8.0, -4.0, 5.0, 9.0};
            const double Angle = FMath::DegreesToRadians(FMath::Clamp(SampleLegProfile(Elevations, Joint - 1, jointCount) + Fold * SampleLegProfile(FoldSigns, Joint - 1, jointCount) + posePush*SampleLegProfile(PushBias, Joint - 1, jointCount) + SampleLegProfile(SwingFold, Joint - 1, jointCount)*poseLift*WalkWeight*FoldStyle*ShapeBend + SampleLegProfile(TuckBias, Joint - 1, jointCount)*poseTuck*WalkWeight*FMath::Max(0.0,Step.Inward)*3.0, -85.0, 85.0));
            const FVector Target = (Planar * FMath::Cos(Angle) + Up * FMath::Sin(Angle)).GetSafeNormal();
            if (!Source.IsNearlyZero() && !Target.IsNearlyZero())
            {
                Current.SetRotation((FQuat::FindBetweenNormals(Source, Target) * Current.GetRotation()).GetNormalized());
            }
            Solved[Joint - 1] = Current;
            if (!bTerminal)
            {
                const FQuat PoseDelta = (Current.GetRotation() * Input[Joint].GetRotation().Inverse()).GetNormalized();
                const FVector NextPosition = Current.GetTranslation() + PoseDelta.RotateVector(InputSegment);
                Current = Input[Joint + 1];
                Current.SetTranslation(NextPosition);
                Current.SetRotation((PoseDelta * Input[Joint + 1].GetRotation()).GetNormalized());
            }
        }
        if (WalkWeight > UE_SMALL_NUMBER || ResolvedSettings.EnableFootGroundIK)
        {
            // The exported terminal bone has no tip child. Estimate its endpoint
            // from the preceding segment; tune ResolvedSettings.TipLengthRatio to match the mesh.
            const double TipLength = FVector::Dist(Solved[jointCount - 2].GetTranslation(), Solved.Last().GetTranslation())
                * FMath::Clamp(static_cast<double>(ResolvedSettings.TipLengthRatio), 0.1, 2.0);
            FVector Tip = Solved.Last().GetTranslation() + Solved.Last().TransformVectorNoScale(Leg.TerminalAxisLocal).GetSafeNormal() * TipLength;
            const FVector RestTip = NeutralTip;
            const double Variation = (1.0 + FMath::Sin(Seed) * FMath::Clamp(Organic, 0.0, 0.5)) * (1.0 + Organic*(0.20-0.35*U));
            const double HeightVariation = (1.0 + FMath::Cos(Seed*1.71) * FMath::Clamp(Organic, 0.0, 0.5)) * (1.0 + Organic*(0.30-0.45*U));
            // Preset distances are reference values at 100 cm leg reach.
            const double strideCap = FMath::Clamp(static_cast<double>(ResolvedSettings.StrideLength)*Reach/100.0, 0.0, Reach*1.1);
            // Convert world cm/s to component units along this segment. At
            // steady velocity: push distance = speed * actual local stance time.
            const FVector forwardWorld = MeshWorld.TransformVectorNoScale(Forward).GetSafeNormal();
            const double localSpeed = MeshWorld.InverseTransformVector(forwardWorld*static_cast<double>(EffectiveMoveSpeed)).Size();
            const double nominalHz = EnableTestWalking && FreezeWalkingPhase
                ? FMath::Clamp(static_cast<double>(ResolvedSettings.WalkFrequency)*SmoothedSpeedRatio, 0.0,
                    FMath::Max(0.1, static_cast<double>(ResolvedSettings.MaxWalkFrequency)))
                : EffectiveWalkFrequency;
            const double localHz = nominalHz*Step.Rate;
            const double RequestedTravel = bCoordinated && ResolvedSettings.VelocityDrivenStride
                ? VelocityStanceTravel(localSpeed, localHz, 1.0 - Swing, strideCap) : strideCap;
            const double baseHalfTravel = 0.5*RequestedTravel*StrideScale*Amplitude*Variation*WalkWeight;
            const double HalfTravel = baseHalfTravel * (bHeavyShape ? Step.Stride : 1.0);
            const double previousHalfTravel = baseHalfTravel * (bHeavyShape ? Step.PreviousStride : 1.0);
            auto LimitTravel = [&](double travel)
            {
                if (bBounded == false)
                {
                    return travel;
                }
                const double Limit = FMath::Max(0.0, HalfSpace - FMath::Max(0.0, static_cast<double>(ResolvedSettings.FootClearance))*0.5);
                // Apply the same existing separation budget to both endpoints.
                const double PhaseSlope = FMath::Max(1.0, static_cast<double>(ResolvedSettings.BodyWaveCycles));
                const double ArcBudget = Gap * FMath::Clamp(2.4 / PhaseSlope, 0.85, 1.8);
                const double AdaptiveLimit = FMath::Lerp(ArcBudget, Limit, FoldAlpha);
                return FMath::Lerp(travel, FMath::Min(travel, AdaptiveLimit), Coordination);
            };
            const double AppliedHalfTravel = LimitTravel(HalfTravel);
            const double previousAppliedHalfTravel = LimitTravel(previousHalfTravel);
            const double LiftHeight = Lift*FMath::Clamp(static_cast<double>(ResolvedSettings.StepHeight)*Reach/100.0,0.0,Reach*0.45)*HeightVariation*WalkWeight*Step.Height;
            DebugRequestedTravel = FMath::Max(DebugRequestedTravel, bHeavyShape ? previousHalfTravel+HalfTravel : HalfTravel*2.0);
            DebugAppliedTravel = FMath::Max(DebugAppliedTravel, bHeavyShape ? previousAppliedHalfTravel+AppliedHalfTravel : AppliedHalfTravel*2.0);
            DebugLiftHeight = FMath::Max(DebugLiftHeight, LiftHeight);
            const FVector UpWorld = MeshWorld.TransformVectorNoScale(Up).GetSafeNormal();
            const double cycleTravel = bHeavyShape
                ? (bSwing ? FMath::Lerp(-previousAppliedHalfTravel, AppliedHalfTravel, ReachPhase)
                    : (2.0*ReachPhase-1.0)*AppliedHalfTravel)*WalkWeight
                : GaitSweep*AppliedHalfTravel*(1.0+(Step.Stride-1.0)*Tuck);
            const FVector CycleTarget = MeshWorld.TransformPosition(RestTip + Forward*cycleTravel);
            // Swing follows a lateral arc; landing and stance remain unchanged.
            const double RestWidth=FMath::Max(0.0,FVector::DotProduct(RestTip-HipPositions[I],Lateral));
            const double Inward=FMath::Clamp(Step.Inward*Reach,-Reach*0.15,RestWidth*0.55);
            const FVector SwingOutWorld=MeshWorld.TransformVector(Lateral*(-Inward*Tuck*WalkWeight));
            // Preserve the normal swing; no shared XY landing destination.
            FVector proceduralWorld = CycleTarget + UpWorld*LiftHeight + SwingOutWorld;
            double baseZ = CycleTarget.Z;
            if (bHold)
            {
                FVector heldWorld = MeshWorld.TransformPosition(Body.TransformPosition(plant.ParticipationStartBodyLocal));
                if (plant.RestClusterOffsetBodyLocal.IsNearlyZero() == false)
                {
                    FVector clusterOffset = MeshWorld.TransformVector(Body.TransformVector(plant.RestClusterOffsetBodyLocal));
                    clusterOffset.Z = 0.0;
                    // Apply before ground query, so existing terrain-height
                    // correction samples the shifted XY instead of the old pose.
                    const FVector vertical = MeshWorld.InverseTransformVectorNoScale(FVector::UpVector).GetSafeNormal();
                    const double radius = FMath::Max(Work.MinReach, Reach*0.88);
                    const FVector holdCS = LimitFreeFootReach(MeshWorld.InverseTransformPosition(heldWorld+clusterOffset),
                        HipPositions[I], vertical, Work.MinReach, radius);
                    heldWorld = MeshWorld.TransformPosition(holdCS);
                }
                proceduralWorld = FMath::Lerp(heldWorld, proceduralWorld, participationAlpha);
                baseZ = FMath::Lerp(heldWorld.Z, baseZ, participationAlpha);
                if (bRestHandoffWake == true)
                {
                    // The first recovery lifts the foot even if its nominal
                    // clock happens to be in stance. Do not double an already
                    // elevated swing. Ground correction still uses baseZ.
                    const double wakeCapacity = FMath::Clamp(static_cast<double>(ResolvedSettings.StepHeight)*Reach/100.0,
                        0.0, Reach*0.45)*HeightVariation*WalkWeight*Step.Height;
                    const double extraLift = FMath::Max(0.0, wakeCapacity*wakeLift
                        - LiftHeight*participationAlpha*FMath::Max(0.0, UpWorld.Z));
                    proceduralWorld.Z += extraLift;
                    DebugLiftHeight = FMath::Max(DebugLiftHeight, wakeCapacity*wakeLift);
                }
            }
            // Capture a sustainable stance pose. Do not inherit a stretched
            // world anchor when transitioning from supporting to resting.
            if (bDynamic && bCaptureRest)
            {
                const FVector vertical = MeshWorld.InverseTransformVectorNoScale(FVector::UpVector).GetSafeNormal();
                const double radius = FMath::Max(Work.MinReach, Reach*0.88);
                const FVector holdCS = LimitFreeFootReach(MeshWorld.InverseTransformPosition(proceduralWorld),
                    HipPositions[I], vertical, Work.MinReach, radius);
                proceduralWorld = MeshWorld.TransformPosition(holdCS);
                baseZ = proceduralWorld.Z;
            }
            FVector nominalQuery = proceduralWorld;
            nominalQuery.Z = baseZ;

            // A PoseHold follows its own segment with terrain-height IK.
            // Actual supporting feet still hold their world anchor. During
            // stop, finish the waking blend before reacquiring idle lock.
            const bool bWantsLock = bUseFootLock && bRestHandoffWake == false
                && (plant.bIsParticipationResting || bSwing == false)
                && (bDynamic == false || (plant.bIsParticipationResting == false
                    && plant.bIsParticipationWaking == false));
            bool bReleased = false;
            bool bDiscarded = false;
            if (plant.bIsAnchorLocked)
            {
                const double anchorDistance = FVector::Dist(MeshWorld.InverseTransformPosition(plant.Anchor), HipPositions[I]);
                if (anchorDistance > FMath::Max(1.0, Reach*3.0))
                {
                    // Teleport/large discontinuity: discard stale world data.
                    plant.bIsAnchorLocked = false;
                    plant.bIsLockReleaseActive = false;
                    plant.AnchorMissTime = 0.0;
                    bDiscarded = true;
                    ++DebugFootLockReleased;
                }
                else if (bWantsLock == false)
                {
                    plant.bIsAnchorLocked = false;
                    plant.AnchorMissTime = 0.0;
                    bReleased = true;
                    ++DebugFootLockReleased;
                }
            }
            FVector query = plant.bIsAnchorLocked ? plant.Anchor : nominalQuery;
            FootRequests[I] = query;
            bool bHit = ResolvedSettings.EnableFootGroundIK && HasGround(FootGround, I, query);
            FVector groundPoint = query;
            if (bHit)
            {
                groundPoint.Z = FootGround[I].Point.Z + ResolvedSettings.FootGroundOffset;
            }
            if (plant.bIsAnchorLocked)
            {
                const double worldReach = Reach*MeshWorld.GetScale3D().GetAbsMax();
                const double xyTolerance = FMath::Clamp(worldReach*0.12, 2.0, 20.0);
                const double zTolerance = FMath::Clamp(worldReach*0.06, 3.0, 12.0);
                const bool bConfirmed = bHit && FootGround.IsValidIndex(I)
                    && FVector::DistSquared2D(FootGround[I].Request, query) <= FMath::Square(xyTolerance)
                    && FMath::Abs(groundPoint.Z - plant.Anchor.Z) <= zTolerance;
                plant.AnchorMissTime = bConfirmed ? 0.0 : plant.AnchorMissTime + TerrainDt;
                if (plant.AnchorMissTime <= FMath::Clamp(static_cast<double>(ResolvedSettings.FootLockGroundGraceTime), 0.0, 0.25))
                {
                    // Async sample misses must not move a reachable anchor.
                    groundPoint = plant.Anchor;
                    bHit = true;
                }
                else
                {
                    plant.bIsAnchorLocked = false;
                    plant.AnchorMissTime = 0.0;
                    bReleased = true;
                    ++DebugFootLockReleased;
                    query = nominalQuery;
                    FootRequests[I] = query;
                    // The old anchor trace cannot stand in for a new surface.
                    bHit = false;
                    groundPoint = query;
                }
            }
            const bool bWasGroundReachable = plant.bGroundReachable;
            const double reachLimit = Reach * (bWasGroundReachable ? 1.02 : 1.0);
            // An existing lock is bounded in the final hip solve, not by
            // a reach-triggered release. It never advances the step clock.
            const bool bGround = bHit && Reach > UE_SMALL_NUMBER
                && (plant.bIsAnchorLocked || FVector::DistSquared(MeshWorld.InverseTransformPosition(groundPoint), HipPositions[I]) <= FMath::Square(reachLimit));
            plant.bGroundReachable = bGround;
            if (bCaptureRest)
            {
                // Real gameplay with ground IK must have a reachable surface
                // during stance. Preview/IK-off can use the virtual plane.
                // When releasing a formerly supported anchor the trace still
                // belongs to that anchor for one frame. Permit pose capture
                // from the previous contact; the new target is traced next.
                if (bSwing == false && (bGround || (bDynamic && bWasGroundReachable)
                    || ResolvedSettings.EnableFootGroundIK == false || EnableTestWalking))
                {
                    plant.ParticipationStartBodyLocal = Body.InverseTransformPosition(MeshWorld.InverseTransformPosition(proceduralWorld));
                    plant.ParticipationHoldSweep = ShapeSweep;
                    plant.ParticipationHoldPush = push*WalkWeight;
                    plant.bParticipationStartValid = true;
                }
                else
                {
                    plant.bIsParticipationResting = false;
                    ++DebugParticipationActive;
                    --DebugParticipationResting;
                }
            }
            if (ResolvedSettings.EnableFootGroundIK)
            {
                UpdateHeightOnlyCorrection(TerrainDt,
                    FMath::Clamp(static_cast<double>(ResolvedSettings.GroundIKBlendTime), 0.0, 1.0),
                    FMath::Max(0.0, static_cast<double>(ResolvedSettings.GroundHeightSmoothTime)),
                    bGround, groundPoint.Z - baseZ,
                    FootHeights[I], plant.GroundIKAlpha, FootHeightValid[I]);
            }
            else
            {
                FootHeights[I] = 0.0;
                FootHeightValid[I] = 0;
                plant.GroundIKAlpha = 0.0;
            }

            // The ordinary V3.26 curve always exists independently of Lock.
            FVector targetWorld = proceduralWorld;
            targetWorld.Z += FootHeights[I]*plant.GroundIKAlpha;
            if (bReleased && bDiscarded == false && plant.bHasActualFoot)
            {
                plant.bIsLockReleaseActive = true;
                plant.LockReleaseElapsed = 0.0;
                plant.LockReleaseDuration = FMath::Clamp(0.22*Swing/FMath::Max(0.1, localHz), 0.035, 0.12);
                plant.LockReleaseOffsetWorld = plant.LastActualFootWorld - targetWorld;
            }
            if (plant.bIsLockReleaseActive)
            {
                if (bReleased == false)
                {
                    plant.LockReleaseElapsed += TerrainDt;
                }
                const double progress = Smoother01(plant.LockReleaseElapsed/FMath::Max(0.01, plant.LockReleaseDuration));
                targetWorld += plant.LockReleaseOffsetWorld*(1.0-progress);
                if (progress >= 1.0)
                {
                    plant.bIsLockReleaseActive = false;
                }
            }
            Work.bLocked = plant.bIsAnchorLocked;
            Work.bLockCandidate = bWantsLock && bGround && plant.bIsAnchorLocked == false
                && plant.bIsLockReleaseActive == false && bReleased == false && bDiscarded == false
                && plant.GroundIKAlpha >= 1.0 - UE_SMALL_NUMBER;
            if (Work.bLocked)
            {
                targetWorld = plant.Anchor;
            }
            Work.Tip = Tip;
            Work.Target = MeshWorld.InverseTransformPosition(targetWorld);
            Work.GroundIKAlpha = plant.GroundIKAlpha;
            Work.bSolve = true;
            if (bGround) ++ValidFootHits;
            if (plant.GroundIKAlpha > UE_SMALL_NUMBER) ++DebugGroundIKFeet;
            DebugGroundIKAlpha = FMath::Max(DebugGroundIKAlpha, plant.GroundIKAlpha);

            // Roll/bob use phase-derived support only, never locked endpoints.
            const double contact = (ResolvedSettings.EnableFootGroundIK
                ? (bGround ? plant.GroundIKAlpha : 0.0) : 1.0)
                * (plant.bIsParticipationResting || bRestHandoffWake ? 0.0 : participationAlpha);
            Work.Contact = contact;
            Work.LiftCapacity = FMath::Clamp(static_cast<double>(ResolvedSettings.StepHeight)*Reach/100.0,0.0,Reach*0.45)*HeightVariation*(bHeavyShape ? Step.Height : 1.0);
            Work.Support = bSwing == false ? contact * FMath::SmoothStep(0.0,0.22,T)
                * (1.0-FMath::SmoothStep(0.72,1.0,T)) : 0.0;
            Work.Impact = bSwing == false ? contact * FMath::Exp(-T*9.0) * FMath::SmoothStep(0.0,0.06,T) : 0.0;
            Work.bResting = plant.bIsParticipationResting;
            Work.bSwing = bRestHandoffWake || (bSwing && Work.bResting == false && participationAlpha > UE_SMALL_NUMBER);
            Work.HandoffSeparationAlpha = bRestHandoffWake ? GetRestHandoffSeparationAlpha(wakeProgress) : 1.0;
            Work.InitialTarget = Work.Target;
        }
    }

    // All targets must exist before any IK is evaluated. Work in component
    // space along the local headward tangent between adjacent same-side hips.
    // Horizontal reach projection preserves the swing height whenever feasible.
    // Body response is vertical bob + axial roll only. SpineFollow owns
    // the horizontal centerline and heading. Targets remain fixed for CCD.
    DebugBodyBob = DebugBodyRoll = DebugFootHeightDifference = 0.0;
    DebugDesiredBob = DebugDesiredRoll = DebugFootReachCorrection = 0.0;
    const int32 BodyCount = AdjustedBody.Num();
    if (BodyReactions.Num() != BodyCount)
    {
        BodyReactions.Init(FBodyReaction(), BodyCount);
    }
    if (BodyCount > 1 && bIsSurfacePathApplied == false)
    {
        struct FLoad { int32 Left=INDEX_NONE, Right=INDEX_NONE; double Roll=0.0; double Drive=0.0; double Valid=0.0; bool bPair=false; };
        TArray<FLoad> Loads; Loads.SetNum(BodyCount);
        for (int32 I=0; I<Legs.Num(); ++I)
        {
            const int32 B=TerrainBones.IndexOfByKey(Legs[I].Body);
            if (!Loads.IsValidIndex(B) || !Pending[I].bSolve) continue;
            if (Legs[I].bLeft) Loads[B].Left=I; else Loads[B].Right=I;
        }
        const double BobAmp=FMath::Clamp(static_cast<double>(ResolvedSettings.BobAmplitude),0.0,100.0);
        const double RollAmp=FMath::Clamp(static_cast<double>(ResolvedSettings.MaxRollAngle),0.0,35.0);
        const double ResponseTime=FMath::Clamp(static_cast<double>(ResolvedSettings.BobResponseTime),0.04,1.0);
        const double Gain=FMath::Clamp(static_cast<double>(ResolvedSettings.BodyDynamicsStrength),0.0,2.0)*WalkWeight;
        const FVector Vertical=MeshWorld.InverseTransformVectorNoScale(FVector::UpVector).GetSafeNormal();
        TArray<FVector> Axes; Axes.SetNum(BodyCount);
        for (int32 B=0; B<BodyCount; ++B)
        {
            const int32 A=FMath::Max(0,B-1), C=FMath::Min(BodyCount-1,B+1);
            FVector F=(AdjustedBody[A].GetTranslation()-AdjustedBody[C].GetTranslation()).GetSafeNormal();
            if (F.IsNearlyZero()) F=AdjustedBody[B].GetRotation().RotateVector(FVector::ForwardVector);
            Axes[B]=F;
            FLoad& L=Loads[B];
            if (!Pending.IsValidIndex(L.Left) || !Pending.IsValidIndex(L.Right)) continue;
            const FPendingLeg& LF=Pending[L.Left]; const FPendingLeg& RF=Pending[L.Right];
            const FVector ShoulderDelta=HipPositions[L.Right]-HipPositions[L.Left];
            // Derive the roll sign from the actual shoulder geometry, not
            // assumed FBX axes or mirror signs. A higher right foot must
            // produce a higher right shoulder relative to the left.
            const double Width=FVector::VectorPlaneProject(ShoulderDelta,F).Size();
            const double Derivative=FVector::DotProduct(FVector::CrossProduct(F,ShoulderDelta),Vertical);
            const double Height=FVector::DotProduct(RF.Target-LF.Target,Vertical);
            DebugFootHeightDifference=FMath::Max(DebugFootHeightDifference,FMath::Abs(Height));
            if (Width>UE_SMALL_NUMBER && FMath::Abs(Derivative)>Width*0.05)
            {
                const double Sign=Derivative>=0.0?1.0:-1.0;
                // Normalize against a typical swing height, rather than the entire
                // shoulder width. Keep the sign derived from real geometry.
                const double HeightScale=FMath::Max(Width*0.10, FMath::Max(LF.LiftCapacity,RF.LiftCapacity)*0.65);
                const double GroundSupport = ResolvedSettings.EnableFootGroundIK ? FMath::Max(LF.Contact, RF.Contact) : 1.0;
                const double heightSignal = FMath::Clamp(Height/FMath::Max(HeightScale,1.0), -1.0, 1.0)*GroundSupport;
                const double loadWeight = FMath::Clamp(static_cast<double>(ResolvedSettings.GroundLoadRollWeight), 0.0, 1.0);
                // Phase-derived support: a swinging foot cannot contribute load.
                const double leftLoad = LF.bSwing == false ? LF.Support : 0.0;
                const double rightLoad = RF.bSwing == false ? RF.Support : 0.0;
                const double loadSignal = FMath::Clamp(leftLoad - rightLoad, -1.0, 1.0);
                // Preserve the height-driven attitude; add a small stance
                // transfer in the physically correct direction.
                L.Roll = RollAmp*FMath::Clamp(heightSignal + loadSignal*loadWeight, -1.0, 1.0)*Sign;
            }
            // Loading and impact are stance-derived proxies. No foot reach
            // error or individual IK clamp is allowed to reshape the body.
            L.Valid=LF.Contact+RF.Contact;
            if (L.Valid>UE_SMALL_NUMBER)
            {
                const double Load=(LF.Support+RF.Support)/L.Valid;
                const double Impact=(LF.Impact+RF.Impact)/L.Valid;
                L.Drive=FMath::Clamp((Load-0.48)*2.8-Impact*0.65,-1.0,1.0);
            }
            L.bPair=true;
        }
        // Attenuate motion on head/tail, which do not have a leg pair.
        for (int32 B=0; B<BodyCount; ++B)
        {
            if (Loads[B].bPair) continue;
            int32 Nearest=INDEX_NONE;
            for (int32 J=0; J<BodyCount; ++J)
                if (Loads[J].bPair && (Nearest==INDEX_NONE || FMath::Abs(J-B)<FMath::Abs(Nearest-B))) Nearest=J;
            if (Nearest!=INDEX_NONE) { Loads[B].Roll=Loads[Nearest].Roll*0.65; }
        }
        // Use arc distance so unequal spine lengths do not distort wavelength.
        TArray<double> Arc; Arc.SetNumZeroed(BodyCount);
        for (int32 B=1; B<BodyCount; ++B)
            Arc[B]=Arc[B-1]+FVector::Dist(AdjustedBody[B].GetTranslation(),AdjustedBody[B-1].GetTranslation());
        const double TotalArc=FMath::Max(Arc.Last(),1.0);
        const bool bFreeze=EnableTestWalking && FreezeWalkingPhase;
        const double Dt=FMath::Clamp(TerrainDt,0.0,0.1);
        // Predatory vertical response is slower; preserve its original roll response.
        const double RollTime = Preset == EKMSegmentLegPreset::Agile ? 0.18 : FMath::Max(ResponseTime,0.12);
        const double RollBlend=1.0-FMath::Exp(-Dt/RollTime);
        const double BobBlend=1.0-FMath::Exp(-Dt/ResponseTime);
        // Broad spatial support kernel: several neighboring pairs share load.
        // No independent sine wave, no per-bone reach clamp, no global IK scale.
        const double Radius=FMath::Max(TotalArc*(Preset == EKMSegmentLegPreset::Agile ? 0.22 : 0.16),1.0);
        TArray<double> Bob; Bob.SetNum(BodyCount);
        DebugSupportDrive=0.0;
        for (int32 B=0; B<BodyCount; ++B)
        {
            double Weighted=0.0, Weight=0.0;
            for (int32 J=0; J<BodyCount; ++J)
            {
                if (Loads[J].Valid<=UE_SMALL_NUMBER) continue;
                const double X=(Arc[J]-Arc[B])/Radius;
                const double W=FMath::Exp(-0.5*X*X)*Loads[J].Valid;
                Weighted+=W*Loads[J].Drive; Weight+=W;
            }
            const double Drive=Weight>UE_SMALL_NUMBER ? FMath::Clamp(Weighted/Weight*2.2,-1.0,1.0) : 0.0;
            DebugSupportDrive=FMath::Max(DebugSupportDrive,FMath::Abs(Drive));
            const double BobGoal=BobAmp*Drive*Gain;
            DebugDesiredBob=FMath::Max(DebugDesiredBob,FMath::Abs(BobGoal));
            FBodyReaction& R=BodyReactions[B];
            R.Value[0]=bFreeze ? BobGoal : FMath::Lerp(R.Value[0],BobGoal,BobBlend);
            R.Velocity[0]=0.0;
            Bob[B]=R.Value[0];
            const double Goal=Loads[B].Roll*Gain;
            DebugDesiredRoll=FMath::Max(DebugDesiredRoll,FMath::Abs(Goal));
            const double Delta=(Goal-R.Value[1])*RollBlend;
            R.Value[1]=bFreeze ? Goal : R.Value[1]+FMath::Clamp(Delta,-90.0*Dt,90.0*Dt);
            R.Velocity[1]=0.0;
        }
        // Mild spatial filtering of roll only; no per-bone height filters.
        const TArray<FBodyReaction> RollSnapshot=BodyReactions;
        for (int32 B=0; B<BodyCount; ++B)
        {
            const int32 A=FMath::Max(0,B-1), C=FMath::Min(BodyCount-1,B+1);
            BodyReactions[B].Value[1]=0.15*RollSnapshot[A].Value[1]+0.70*RollSnapshot[B].Value[1]+0.15*RollSnapshot[C].Value[1];
        }
        const TArray<FBodyReaction>& Raw=BodyReactions;
        TArray<FTransform> Reacted=AdjustedBody;
        for (int32 B=0; B<BodyCount; ++B)
        {
            const double Roll=FMath::DegreesToRadians(Raw[B].Value[1]);
            Reacted[B].SetTranslation(AdjustedBody[B].GetTranslation()+Vertical*Bob[B]);
            Reacted[B].SetRotation((FQuat(Axes[B],Roll)*AdjustedBody[B].GetRotation()).GetNormalized());
            DebugBodyBob=FMath::Max(DebugBodyBob,FMath::Abs(Bob[B]));
            DebugBodyRoll=FMath::Max(DebugBodyRoll,FMath::Abs(FMath::RadiansToDegrees(Roll)));
            bool Found=false;
            for (FBoneTransform& Bone : OutBoneTransforms)
                if (Bone.BoneIndex==TerrainBones[B]) { Bone.Transform=Reacted[B]; Found=true; break; }
            if (!Found) OutBoneTransforms.Emplace(TerrainBones[B],Reacted[B]);
        }
        for (int32 I=0; I<Legs.Num(); ++I)
        {
            FPendingLeg& W=Pending[I];
            const int32 B=TerrainBones.IndexOfByKey(Legs[I].Body);
            if (!Reacted.IsValidIndex(B)) continue;
            const FTransform& Before=AdjustedBody[B]; const FTransform& After=Reacted[B];
            const FQuat Q=(After.GetRotation()*Before.GetRotation().Inverse()).GetNormalized();
            auto MovePoint=[&](const FVector& P){return After.GetTranslation()+Q.RotateVector(P-Before.GetTranslation());};
            auto MoveBone=[&](FTransform& T){T.SetTranslation(MovePoint(T.GetTranslation())); T.SetRotation((Q*T.GetRotation()).GetNormalized());};
            if (OutBoneTransforms.IsValidIndex(W.RootOutput)) MoveBone(OutBoneTransforms[W.RootOutput].Transform);
            for (FTransform& T : W.Solved) MoveBone(T);
            W.Tip=MovePoint(W.Tip);
            // Spine wave/roll carry the joints, not an existing world contact.
            if (W.bLocked == false)
            {
                const FVector beforeWorld = MeshWorld.TransformPosition(W.Target);
                FVector movedWorld = MeshWorld.TransformPosition(MovePoint(W.Target));
                movedWorld.Z = FMath::Lerp(movedWorld.Z, beforeWorld.Z, W.GroundIKAlpha);
                W.Target = MeshWorld.InverseTransformPosition(movedWorld);
            }
            else
            {
                W.Target = MeshWorld.InverseTransformPosition(FootPlants[I].Anchor);
            }
            W.InitialTarget = W.Target;
            W.Forward=Q.RotateVector(W.Forward).GetSafeNormal();
            W.Up=Q.RotateVector(W.Up).GetSafeNormal();
            HipPositions[I]=MovePoint(HipPositions[I]); BodyPositions[I]=After.GetTranslation();
        }
    }
    auto ClampReach = [&](int32 I)
    {
        FPendingLeg& W = Pending[I];
        if (!W.bSolve) return;
        const double reachRatio = W.bLocked ? 0.985 : (bDynamic && W.bResting ? 0.90 : 0.98);
        const double swingRatio = FMath::Clamp(static_cast<double>(ResolvedSettings.SwingReachRatio), 0.70, 1.0);
        double radius = FMath::Max(0.0, W.Reach * (W.bSwing && W.bLocked == false ? FMath::Min(reachRatio, swingRatio) : reachRatio));
        const FVector before = W.Target;
        if (W.bLocked)
        {
            // Only an actually unreachable contact may slide. Project onto
            // physical reach, retaining ground height whenever possible.
            radius = FMath::Max(W.MinReach, radius);
            const FVector vertical = MeshWorld.InverseTransformVectorNoScale(FVector::UpVector).GetSafeNormal();
            W.Target = LimitFreeFootReach(W.Target, HipPositions[I], vertical, W.MinReach, radius);
        }
        else if (W.bSwing || (bDynamic && W.bResting))
        {
            radius = FMath::Max(W.MinReach, radius);
            const FVector vertical = bDynamic && W.bResting
                ? MeshWorld.InverseTransformVectorNoScale(FVector::UpVector).GetSafeNormal() : W.Up;
            W.Target = LimitFreeFootReach(W.Target, HipPositions[I], vertical, W.MinReach, radius);
        }
        FVector delta = W.Target - HipPositions[I];
        const double distance = delta.Size();
        const double minRadius = FMath::Min(W.MinReach, radius);
        if (distance > radius && distance > UE_SMALL_NUMBER)
        {
            delta *= radius/distance;
        }
        else if (distance < minRadius)
        {
            FVector direction = delta.GetSafeNormal();
            if (direction.IsNearlyZero())
            {
                direction = (W.Tip - HipPositions[I]).GetSafeNormal();
                if (direction.IsNearlyZero()) direction = FVector::ForwardVector;
            }
            delta = direction*minRadius;
        }
        W.Target = HipPositions[I] + delta;
        if (W.bLocked)
        {
            // Commit only the minimal geometric correction. Holding the old
            // impossible anchor would cause a rubber-band return next frame.
            if (FVector::DistSquared(before, W.Target) > 1.e-8)
            {
                FootPlants[I].Anchor = MeshWorld.TransformPosition(W.Target);
            }
            FootRequests[I] = FootPlants[I].Anchor;
        }
        DebugFootReachCorrection = FMath::Max(DebugFootReachCorrection, FVector::Dist(before, W.Target));
    };
    for (int32 I=0; I<Pending.Num(); ++I) ClampReach(I);
    const double Separation = FMath::Clamp(static_cast<double>(ResolvedSettings.SeparationStrength),0.0,1.0);
    auto PairAxis = [&](int32 I, int32 J, FVector& Axis, double& MinGap)
    {
        if (!Pending[I].bSolve || !Pending[J].bSolve) return false;
        FVector D = HipPositions[I]-HipPositions[J];
        D.Z = 0.0;
        const double Gap = D.Size();
        if (Gap <= UE_SMALL_NUMBER) return false;
        Axis = D / Gap;
        // Keep at least half of the actual local hip spacing. Scale with
        // compression rather than imposing a fixed maximum stride per foot.
        MinGap = Gap * 0.75 * Separation;
        if (bDynamic && (Pending[I].bResting || Pending[J].bResting))
        {
            // Any neighboring pose-hold may meet a walking foot. Do not
            // partition by PairIndex or force targets together.
            MinGap *= 0.06;
        }
        else if (bDynamic)
        {
            const double recoveryAlpha = FMath::Min(Pending[I].HandoffSeparationAlpha, Pending[J].HandoffSeparationAlpha);
            MinGap *= FMath::Lerp(0.06, 1.0, recoveryAlpha);
        }
        return true;
    };
    // Alternating sweeps reduce head/tail bias; locked endpoints never separate.
    for (int32 Pass=0; Pass<12 && Separation>0.0; ++Pass)
    {
        for (int32 K=0; K<Legs.Num(); ++K)
        {
            const int32 I = (Pass&1) ? Legs.Num()-1-K : K;
            const int32 J = Legs[I].Neighbors[1];
            if (!Pending.IsValidIndex(J)) continue;
            FVector Axis; double MinGap;
            if (!PairAxis(I,J,Axis,MinGap)) continue;
            FPendingLeg& A = Pending[I]; FPendingLeg& B = Pending[J];
            const double Deficit = MinGap - FVector::DotProduct(A.Target-B.Target,Axis);
            if (Deficit <= 0.01) continue;
            if (A.bLocked && B.bLocked) continue;
            const double shareA = A.bLocked ? 0.0 : (B.bLocked ? 1.0
                : (A.bResting == B.bResting ? 0.5
                    : (bDynamic ? (A.bResting ? 0.85 : 0.15) : (A.bResting ? 0.15 : 0.85))));
            A.Target += Axis*(Deficit*shareA);
            B.Target -= Axis*(Deficit*(1.0-shareA));
            ClampReach(I); ClampReach(J);
        }
    }
    for (int32 I=0; I<Legs.Num(); ++I)
    {
        const int32 J = Legs[I].Neighbors[1];
        if (!Pending.IsValidIndex(J) || Separation<=0.0) continue;
        FVector Axis; double MinGap;
        if (!PairAxis(I,J,Axis,MinGap)) continue;
        if (FVector::DotProduct(Pending[I].InitialTarget-Pending[J].InitialTarget,Axis)<MinGap) ++DebugSeparatedPairs;
        DebugRemainingOverlap = FMath::Max(DebugRemainingOverlap,MinGap-FVector::DotProduct(Pending[I].Target-Pending[J].Target,Axis));
    }
    // Only now solve each rigid chain against its corrected endpoint.
    const bool bTrackRestSlip = IsRestHandoffEnabled() && ResolvedSettings.bIsRestSlipReleaseEnabled;
    for (int32 I=0; I<Legs.Num(); ++I)
    {
        const FKMSegmentLegRuntime& Leg = Legs[I];
        FPendingLeg& Work = Pending[I];
        TArray<FTransform, TInlineAllocator<8>>& Solved = Work.Solved;
        const int32 jointCount = Solved.Num();
        if (jointCount < 2 || Leg.Bones.Num() != jointCount + 1)
        {
            FootPlants[I].bHasRestSlipSample = false;
            continue;
        }
        if (Work.bSolve)
        {
            const FVector TargetWorld = MeshWorld.TransformPosition(Work.Target);
            FootDebugTargets[I] = TargetWorld;
            FFootPlantState& plant = FootPlants[I];
            if (Work.bLockCandidate)
            {
                // Capture the final reachable touchdown after body transport
                // and neighbour separation, not a premature forecast point.
                plant.Anchor = TargetWorld;
                plant.bIsAnchorLocked = true;
                plant.AnchorMissTime = 0.0;
                Work.bLocked = true;
                FootRequests[I] = plant.Anchor;
            }
            if (Work.bLocked)
            {
                ++DebugPlantedFeet;
                SolveLockedLegIK(Solved, Work.Tip, Work.Target);
            }
            else
            {
                SolveLegIK(Solved, Work.Tip, Work.Target, Work.Forward, Work.JointCorridor);
            }
            DebugIKError = FMath::Max(DebugIKError,FVector::Dist(Work.Tip,Work.Target));
        }
        const double DebugTipLength = FVector::Dist(Solved[jointCount - 2].GetTranslation(),Solved.Last().GetTranslation()) * FMath::Clamp(static_cast<double>(ResolvedSettings.TipLengthRatio),0.1,2.0);
        FootDebugActual[I] = MeshWorld.TransformPosition(Solved.Last().GetTranslation()+Solved.Last().TransformVectorNoScale(Leg.TerminalAxisLocal).GetSafeNormal()*DebugTipLength);
        FFootPlantState& actualPlant = FootPlants[I];
        actualPlant.PreviousActualFootWorld = actualPlant.LastActualFootWorld;
        actualPlant.bHasPreviousActualFoot = actualPlant.bHasEncounterSample;
        actualPlant.bHasEncounterSample = true;
        actualPlant.LastActualFootWorld = FootDebugActual[I];
        actualPlant.bHasActualFoot = true;
        if (bTrackRestSlip == true && actualPlant.bIsParticipationResting == true
            && actualPlant.bParticipationStartValid == true)
        {
            const bool bCanSample = Work.bSolve && Work.bResting
                && (ResolvedSettings.EnableFootGroundIK == false || EnableTestWalking
                    || (actualPlant.bGroundReachable && actualPlant.GroundIKAlpha >= 0.90));
            const FTransform body = GetAdjusted(Leg.Body, Leg.Body);
            const FVector clusterDeltaWorld = MeshWorld.TransformVector(body.TransformVector(
                actualPlant.RestClusterOffsetBodyLocal - actualPlant.RestSlipPreviousClusterOffsetBodyLocal));
            const double gap = FMath::Max(actualPlant.ParticipationHipGapWorld, actualPlant.RestSlipReferenceGapWorld);
            // Reject implausible inter-frame jumps but allow high-speed
            // physical movement and low-FPS evaluations.
            const double maxSampleDistance = FMath::Max(3.0*gap,
                gap + 3.0*FMath::Max(0.0, static_cast<double>(EffectiveMoveSpeed))*TerrainDt);
            actualPlant.UpdateRestSlipSample(FootDebugActual[I], clusterDeltaWorld, bCanSample, maxSampleDistance);
        }
        else
        {
            actualPlant.ResetRestSlip();
        }
        if (Work.bLocked)
        {
            DebugFootLockError = FMath::Max(DebugFootLockError, FVector::Dist(FootDebugActual[I], FootPlants[I].Anchor));
        }
        if (Work.bSolve == false)
        {
            // No procedural solve: exact FK pose.
            FootDebugTargets[I] = FootDebugActual[I];
        }
        if (WalkWeight <= UE_SMALL_NUMBER && !ResolvedSettings.EnableFootGroundIK)
        {
            FootRequests[I] = FootDebugActual[I];
            FootDebugTargets[I] = FootDebugActual[I];
            FootHeightValid[I] = 0;
            FootPlants[I].bValid = false;
        }
        for (int32 Joint = 1; Joint <= jointCount; ++Joint)
        {
            // FK/IK changes only rotation and translation. Keep inherited scale.
            OutBoneTransforms.Add(FBoneTransform(Leg.Bones[Joint], Solved[Joint - 1]));
        }
    }
}

void FKMAnimNode_SegmentLeg::SolveLockedLegIK(TArray<FTransform, TInlineAllocator<8>>& solved, FVector& tip, const FVector& target) const
{
    const int32 count = solved.Num();
    if (count < 2)
    {
        return;
    }
    TArray<FVector, TInlineAllocator<9>> original;
    TArray<FVector, TInlineAllocator<9>> points;
    TArray<double, TInlineAllocator<9>> lengths, suffixMax, suffixMin;
    original.SetNum(count + 1);
    lengths.SetNum(count);
    suffixMax.Init(0.0, count + 1);
    suffixMin.Init(0.0, count + 1);
    for (int32 index = 0; index < count; ++index)
    {
        original[index] = solved[index].GetTranslation();
    }
    original[count] = tip;
    points = original;
    double longest = 0.0;
    for (int32 index = count - 1; index >= 0; --index)
    {
        lengths[index] = FVector::Dist(original[index], original[index + 1]);
        suffixMax[index] = suffixMax[index + 1] + lengths[index];
        longest = FMath::Max(longest, lengths[index]);
        suffixMin[index] = FMath::Max(0.0, 2.0*longest - suffixMax[index]);
    }
    const FVector root = original[0];
    FVector direction = (target - root).GetSafeNormal();
    if (direction.IsNearlyZero())
    {
        direction = (tip - root).GetSafeNormal();
        if (direction.IsNearlyZero()) direction = FVector::ForwardVector;
    }
    const double distance = FVector::Dist(target, root);
    const double radius = FMath::Clamp(distance, suffixMin[0], suffixMax[0]);
    const FVector goal = FMath::Abs(distance - radius) <= 1.e-6 ? target : root + direction*radius;
    auto Direction = [](const FVector& delta, const FVector& fallback)
    {
        const FVector normalized = delta.GetSafeNormal();
        return normalized.IsNearlyZero() ? fallback.GetSafeNormal() : normalized;
    };
    // FABRIK preserves the current bend as its seed and ignores the swing
    // corridor for a contact. Fixed root and fixed endpoint are the constraints.
    constexpr double tolerance = 0.025;
    const int32 iterations = FMath::Clamp(ResolvedSettings.FootLockIKIterations, 1, 64);
    for (int32 iter = 0; iter < iterations && FVector::DistSquared(points[count], goal) > FMath::Square(tolerance); ++iter)
    {
        points[count] = goal;
        for (int32 index = count - 1; index >= 0; --index)
        {
            points[index] = points[index + 1] + Direction(points[index] - points[index + 1], original[index] - original[index + 1])*lengths[index];
        }
        points[0] = root;
        for (int32 index = 0; index < count; ++index)
        {
            points[index + 1] = points[index] + Direction(points[index + 1] - points[index], original[index + 1] - original[index])*lengths[index];
        }
    }
    if (FVector::DistSquared(points[count], goal) > FMath::Square(tolerance))
    {
        // Near full extension or a singular bend, iterative convergence can
        // be slow. Construct a feasible triangle at each joint, keeping the
        // remaining chain inside its exact radial reach interval. No stretching.
        const TArray<FVector, TInlineAllocator<9>> preferred = points;
        points[0] = root;
        for (int32 index = 0; index < count - 1; ++index)
        {
            const FVector toGoal = goal - points[index];
            const double d = toGoal.Size();
            const double length = lengths[index];
            if (length <= UE_SMALL_NUMBER)
            {
                points[index + 1] = points[index];
                continue;
            }
            if (d <= UE_SMALL_NUMBER)
            {
                FVector bend = Direction(preferred[index + 1] - points[index], original[index + 1] - original[index]);
                if (bend.IsNearlyZero()) bend = FVector::ForwardVector;
                points[index + 1] = points[index] + bend*length;
                continue;
            }
            const FVector axis = toGoal/d;
            const double low = FMath::Max(FMath::Abs(d - length), suffixMin[index + 1]);
            const double high = FMath::Min(d + length, suffixMax[index + 1]);
            const double remaining = FMath::Clamp(FVector::Dist(preferred[index + 1], goal), FMath::Min(low, high), high);
            const double cosine = FMath::Clamp((d*d + length*length - remaining*remaining)/(2.0*d*length), -1.0, 1.0);
            FVector perpendicular = SafePlaneDirection(preferred[index + 1] - points[index], axis, original[index + 1] - original[index]);
            if (perpendicular.IsNearlyZero())
            {
                const FVector basis = FMath::Abs(axis.Z) < 0.9 ? FVector::UpVector : FVector::ForwardVector;
                perpendicular = FVector::CrossProduct(axis, basis).GetSafeNormal();
            }
            const double sine = FMath::Sqrt(FMath::Max(0.0, 1.0 - cosine*cosine));
            points[index + 1] = points[index] + (axis*cosine + perpendicular*sine)*length;
        }
        points[count] = goal;
    }
    // Transport each original rotation to its solved outgoing direction.
    // Keep signed scale untouched, and never translate the root of the chain.
    for (int32 index = 0; index < count; ++index)
    {
        const FVector before = (original[index + 1] - original[index]).GetSafeNormal();
        const FVector after = (points[index + 1] - points[index]).GetSafeNormal();
        if (!before.IsNearlyZero() && !after.IsNearlyZero())
        {
            const FQuat rotation = FQuat::FindBetweenNormals(before, after).GetNormalized();
            solved[index].SetRotation((rotation*solved[index].GetRotation()).GetNormalized());
        }
        solved[index].SetTranslation(points[index]);
    }
    tip = points[count];
}

void FKMAnimNode_SegmentLeg::SolveLegIK(TArray<FTransform, TInlineAllocator<8>>& Solved, FVector& Tip, const FVector& Target,
    const FVector& Forward, double JointCorridor) const
{
    // Soft proximal-joint corridor. Endpoint convergence remains the primary
    // objective; reject rotations that make proximal crowding worse without
    // enough improvement in the endpoint. Rigid rotations preserve lengths.
    const int32 jointCount = Solved.Num();
    if (jointCount < 2)
    {
        return;
    }
    const FVector Hip = Solved[0].GetTranslation();
    TArray<FVector, TInlineAllocator<8>> Preferred;
    Preferred.SetNum(jointCount);
    for (int32 K=0; K<jointCount; ++K) Preferred[K]=Solved[K].GetTranslation();
    const double Separation = FMath::Clamp(static_cast<double>(ResolvedSettings.SeparationStrength),0.0,1.0);
    const bool bConstrain = Separation > UE_SMALL_NUMBER && JointCorridor > UE_SMALL_NUMBER && !Forward.IsNearlyZero();
    auto JointPenalty = [&](int32 K, const FVector& Point)
    {
        if (!bConstrain || K == 0) return 0.0;
        const double Limit = JointCorridor * (0.45 + 0.55 * K);
        return FMath::Square(FMath::Max(0.0,FMath::Abs(FVector::DotProduct(Point-Hip,Forward))-Limit)) + 0.035*FVector::DistSquared(Point,Preferred[K]);
    };
    for (int32 Iter = 0; Iter < FMath::Clamp(ResolvedSettings.IKIterations, 1, 16); ++Iter)
    {
        if (FVector::DistSquared(Tip, Target) < 0.25) break;
        for (int32 J = jointCount - 1; J >= 0; --J)
        {
            const FVector Pivot = Solved[J].GetTranslation();
            const FVector A = (Tip - Pivot).GetSafeNormal();
            const FVector B = (Target - Pivot).GetSafeNormal();
            if (A.IsNearlyZero() || B.IsNearlyZero()) continue;
            FQuat Delta = FQuat::FindBetweenNormals(A, B).GetNormalized();
            // Limit individual corrections to reduce knee flips.
            const double Angle = Delta.GetAngle();
            if (Angle > PI / 9.0) Delta = FQuat::Slerp(FQuat::Identity, Delta, (PI / 9.0) / Angle).GetNormalized();
            if (bConstrain)
            {
                double OldPenalty = 0.0;
                for (int32 K=J; K<jointCount; ++K) OldPenalty += JointPenalty(K,Solved[K].GetTranslation());
                const double OldCost = FVector::DistSquared(Tip,Target) + Separation*1.5*OldPenalty;
                bool bAccepted = false;
                for (int32 Trial=0; Trial<4; ++Trial)
                {
                    double NewPenalty = 0.0;
                    for (int32 K=J; K<jointCount; ++K)
                        NewPenalty += JointPenalty(K,Pivot+Delta.RotateVector(Solved[K].GetTranslation()-Pivot));
                    const FVector Candidate = Pivot+Delta.RotateVector(Tip-Pivot);
                    if (FVector::DistSquared(Candidate,Target)+Separation*1.5*NewPenalty <= OldCost)
                    { bAccepted=true; break; }
                    Delta=FQuat::Slerp(FQuat::Identity,Delta,0.5).GetNormalized();
                }
                if (!bAccepted) continue;
            }
            for (int32 K = J; K < jointCount; ++K)
            {
                Solved[K].SetTranslation(Pivot + Delta.RotateVector(Solved[K].GetTranslation() - Pivot));
                Solved[K].SetRotation((Delta * Solved[K].GetRotation()).GetNormalized());
            }
            Tip = Pivot + Delta.RotateVector(Tip - Pivot);
        }
    }
}



void FKMAnimNode_SegmentLeg::GatherDebugData(FNodeDebugData& DebugData)
{
    FString Line = DebugData.GetNodeName(this);
    Line += FString::Printf(TEXT(" (Preset: %d, Detail: %s, Legs: %d/%d, Actual: %.1f, Effective: %.1f, Phase: %.3f)"), static_cast<int32>(Preset), EnableDetailTuning ? TEXT("ON") : TEXT("OFF"), Legs.Num(), FMath::Clamp(LegPairCount, 1, 64) * 2, CachedMoveSpeed, EffectiveMoveSpeed, WalkPhase);
    Line += FString::Printf(TEXT(" [JointCount excluding root: %d]"), FMath::Clamp(LegJointCount, 2, 8));
    Line += FString::Printf(TEXT(" [GroundIK Active %d/%d MaxAlpha %.2f]"), DebugGroundIKFeet, Legs.Num(), DebugGroundIKAlpha);
    Line += FString::Printf(TEXT(" [Terrain Spine: %d/%d Foot: %d/%d]"), ValidSpineHits, TerrainBones.Num(), ValidFootHits, Legs.Num());
    if (RootScaleOnly) Line += TEXT(" [ROOT SCALE ONLY: FK/IK OFF]");
    Line += FString::Printf(TEXT(" [UniformScale %.3f, NegativeScaleBones %d, RefHandednessMismatch %d]"), SafeLegScale(ResolvedSettings.LegLengthScale), NegativeScaleBones, ScaleHandednessMismatch);
    Line += FString::Printf(TEXT(" [Speed Reported %.1f Measured %.1f Fallback %s Weight %.2f Hz %.2f]"),
        ReportedMoveSpeed, MeasuredMoveSpeed, bUsingMeasuredSpeed ? TEXT("ON") : TEXT("OFF"), WalkWeight,
        EffectiveWalkFrequency);
    Line += FString::Printf(TEXT(" [Resolved Freq %.2f Stride %.1f Step %.1f Stance %.2f Waves %.2f Extension %.2f]"),
        ResolvedSettings.WalkFrequency, ResolvedSettings.StrideLength, ResolvedSettings.StepHeight,
        IsHeavyCoordinatedTiming() ? GetHeavyStanceGoal() : 1.0 - GetSwingFraction(ResolvedSettings), ResolvedSettings.BodyWaveCycles, ResolvedSettings.LegExtensionRatio);
    Line += FString::Printf(TEXT(" [Alternating %s SidePhase %.1f deg RefSpeed %.1f MaxHz %.2f Cycle %.3fs]"),
        IsHeavyCoordinatedTiming() ? TEXT("COORDINATED") : (IsHeavyIndependentTiming() ? TEXT("SOFT") : (ResolvedSettings.StrictAlternatingGait ? TEXT("ON") : TEXT("OFF"))),
        (IsHeavyCoordinatedTiming() || ResolvedSettings.StrictAlternatingGait) ? 180.0 : static_cast<double>(ResolvedSettings.LeftRightPhaseOffset),
        ResolvedSettings.ReferenceMoveSpeed, ResolvedSettings.MaxWalkFrequency,
        EffectiveWalkFrequency > UE_SMALL_NUMBER ? 1.0 / EffectiveWalkFrequency : 0.0);
    Line += FString::Printf(TEXT(" [TargetTravel Max Requested %.1f Applied %.1f Lift %.1f IKError %.1f]"),
        DebugRequestedTravel, DebugAppliedTravel, DebugLiftHeight, DebugIKError);
    if (Preset == EKMSegmentLegPreset::Heavy && OrganicSteps.IsEmpty() == false)
    {
        double minStride = TNumericLimits<double>::Max(), maxStride = 0.0;
        double minHeight = TNumericLimits<double>::Max(), maxHeight = 0.0;
        int32 highSteps = 0;
        for (const FOrganicStep& step : OrganicSteps)
        {
            minStride = FMath::Min(minStride, step.Stride);
            maxStride = FMath::Max(maxStride, step.Stride);
            minHeight = FMath::Min(minHeight, step.Height);
            maxHeight = FMath::Max(maxHeight, step.Height);
            highSteps += step.Height >= 1.4 ? 1 : 0;
        }
        Line += FString::Printf(TEXT(" [Heavy Shape Stride %.2f-%.2f Lift %.2f-%.2f High %d/%d]"),
            minStride, maxStride, minHeight, maxHeight, highSteps, OrganicSteps.Num());
    }
    if (IsHeavyCoordinatedTiming() == true && OrganicSteps.IsEmpty() == false)
    {
        double minStance = 1.0, maxStance = 0.0;
        double minRate = TNumericLimits<double>::Max(), maxRate = 0.0;
        int32 stanceCount = 0, bothReachPairs = 0;
        for (int32 index = 0; index < OrganicSteps.Num(); ++index)
        {
            const FOrganicStep& step = OrganicSteps[index];
            minStance = FMath::Min(minStance, 1.0 - step.Swing);
            maxStance = FMath::Max(maxStance, 1.0 - step.Swing);
            minRate = FMath::Min(minRate, step.Rate);
            maxRate = FMath::Max(maxRate, step.Rate);
            stanceCount += step.Phase >= step.Swing ? 1 : 0;
            const int32 opposite = Legs[index].Opposite;
            if (Legs[index].bLeft == true && OrganicSteps.IsValidIndex(opposite) == true)
            {
                const FOrganicStep& other = OrganicSteps[opposite];
                const double reach = PolishedHeavyReach(step.Phase/step.Swing, step.Swing, ResolvedSettings.RecoverySmoothness);
                const double otherReach = PolishedHeavyReach(other.Phase/other.Swing, other.Swing, ResolvedSettings.RecoverySmoothness);
                if (step.Phase < step.Swing && other.Phase < other.Swing
                    && reach > 0.0 && reach < 1.0 && otherReach > 0.0 && otherReach < 1.0)
                {
                    ++bothReachPairs;
                }
            }
        }
        Line += FString::Printf(TEXT(" [Heavy Coordinated %s Hz %.2f-%.2f StanceRatio %.2f-%.2f ScheduledStance %d/%d BothReachPairs %d]"),
            ResolvedSettings.HeavyTailToHeadWave ? TEXT("TailToHead") : TEXT("HeadToTail"),
            minRate*EffectiveWalkFrequency, maxRate*EffectiveWalkFrequency,
            minStance, maxStance, stanceCount, OrganicSteps.Num(), bothReachPairs);
    }
    if (IsHeavyIndependentTiming() == true && OrganicSteps.IsEmpty() == false)
    {
        double minStance = 1.0, maxStance = 0.0;
        double minRate = TNumericLimits<double>::Max(), maxRate = 0.0;
        int32 swingCount = 0, hoverCount = 0, bothSwingPairs = 0;
        for (int32 index = 0; index < OrganicSteps.Num(); ++index)
        {
            const FOrganicStep& step = OrganicSteps[index];
            minStance = FMath::Min(minStance, 1.0 - step.Swing);
            maxStance = FMath::Max(maxStance, 1.0 - step.Swing);
            minRate = FMath::Min(minRate, step.Rate);
            maxRate = FMath::Max(maxRate, step.Rate);
            if (step.Phase < step.Swing)
            {
                ++swingCount;
                const double progress = step.Phase / step.Swing;
                const double start = 0.40*(1.0 - step.HoverFraction);
                hoverCount += step.HoverFraction > 0.0 && progress >= start
                    && progress <= start + step.HoverFraction ? 1 : 0;
                const int32 opposite = Legs[index].Opposite;
                if (Legs[index].bLeft == true && OrganicSteps.IsValidIndex(opposite) == true
                    && OrganicSteps[opposite].Phase < OrganicSteps[opposite].Swing)
                {
                    ++bothSwingPairs;
                }
            }
        }
        Line += FString::Printf(TEXT(" [Heavy Independent: SampledHz %.2f-%.2f Stance %.2f-%.2f Swing %d/%d Hover %d BothSwingPairs %d]"),
            minRate*EffectiveWalkFrequency, maxRate*EffectiveWalkFrequency,
            minStance, maxStance, swingCount, OrganicSteps.Num(), hoverCount, bothSwingPairs);
    }
    if (IsHeavyCoordinatedTiming() && ResolvedSettings.EnableAlternatingSegmentGait)
    {
        Line += FString::Printf(TEXT(" [SegmentPhase %.1f deg Variation %.2f]"),
            static_cast<double>(ResolvedSettings.SegmentPhaseOffset)*360.0, ResolvedSettings.SegmentPhaseVariation);
    }
    Line += TEXT(" [V4.01 SurfaceProfile / V3.35 Walking]");
    Line += FString::Printf(TEXT(" [Surface %s BodyOnly %s Path %s Probes %d HeadLift %.2f LinkError %.4f]"),
        bIsSurfaceTraversalEnabled ? TEXT("ON") : TEXT("OFF"),
        bIsSurfaceTraversalEnabled && bIsSurfaceBodyOnly ? TEXT("ON") : TEXT("OFF"),
        bIsSurfacePathApplied ? TEXT("OK") : TEXT("Fallback"),
        DebugSurfaceHits,DebugSurfaceHeadLift,DebugSurfaceLinkError);
    Line += FString::Printf(TEXT(" [RestCluster %s Pairs %d Triples %d]"),
        ResolvedSettings.bIsRestClusteringEnabled ? TEXT("ON") : TEXT("OFF"),
        DebugRestClusterPairs, DebugRestClusterTriples);
    Line += FString::Printf(TEXT(" [RestClusterTimedRelease %s Pending %d Released %d]"),
        IsRestClusterTimedReleaseEnabled() ? TEXT("ON") : TEXT("OFF"),
        DebugRestClusterReleasePending, DebugRestClusterReleased);
    Line += FString::Printf(TEXT(" [RestClusterPose Hold %d Release %d Done %d]"),
        DebugRestClusterPoseHolding, DebugRestClusterPoseReleasing, DebugRestClusterPoseReleased);
    Line += FString::Printf(TEXT(" [RestHandoff %s Encounter %d Timeout %d Deferred %d]"),
        IsRestHandoffEnabled() ? TEXT("ON") : TEXT("OFF"), DebugRestEncounterWakes,
        DebugRestTimeoutWakes, DebugRestHandoffDeferred);
    Line += FString::Printf(TEXT(" [RestSlip %s Wake %d Max %.2f / %.2f gap]"),
        IsRestHandoffEnabled() && ResolvedSettings.bIsRestSlipReleaseEnabled ? TEXT("ON") : TEXT("OFF"),
        DebugRestSlipWakes, DebugRestSlipMaxRatio, static_cast<double>(ResolvedSettings.RestSlipDistanceRatio));
    Line += FString::Printf(TEXT(" [NearbyPairs %d BudgetDeficit %d Handoffs %d]"),
        DebugFootprintGroups, DebugGroupWaiting, DebugGroupHandoffs);
    Line += FString::Printf(TEXT(" [FootLock %d/%d ErrorWorld %.3f Releases %d]"),
        DebugPlantedFeet, Legs.Num(), DebugFootLockError, DebugFootLockReleased);
    Line += FString::Printf(TEXT(" [Participation Target %d Active %d Resting %d Waking %d]"),
        DebugParticipationTarget, DebugParticipationActive, DebugParticipationResting, DebugParticipationWaking);
    int32 Counts[6]={};
    for (const FOrganicStep& S : OrganicSteps) ++Counts[static_cast<int32>(S.Stage)];
    Line += FString::Printf(TEXT(" [Organic Release %d Fold %d Reach %d Plant %d Load %d Push %d]"), Counts[0],Counts[1],Counts[2],Counts[3],Counts[4],Counts[5]);
    Line += FString::Printf(TEXT(" [Separation ConflictingPairs %d RemainingGapError %.1f]"), DebugSeparatedPairs, DebugRemainingOverlap);
    Line += FString::Printf(TEXT(" [Body Dynamics DesiredBobCS %.1f AppliedBobCS %.1f DesiredRoll %.1f Roll %.1f FootHeightDifferenceCS %.1f]"), DebugDesiredBob, DebugBodyBob, DebugDesiredRoll, DebugBodyRoll, DebugFootHeightDifference);
    Line += FString::Printf(TEXT(" [SupportBob Drive %.2f Amplitude %.1f Response %.2f FootReachCorrectionCS %.1f]"), DebugSupportDrive, ResolvedSettings.BobAmplitude, ResolvedSettings.BobResponseTime, DebugFootReachCorrection);
    DebugData.AddDebugItem(Line);
    ComponentPose.GatherDebugData(DebugData);
}
