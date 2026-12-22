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
        S.StepHeight = 35.0f;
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
        return;
    }
    switch (Preset)
    {
    case EKMSegmentLegPreset::Heavy: ResolvedSettings = HeavyDetails; break;
    case EKMSegmentLegPreset::Crawling: ResolvedSettings = CrawlingDetails; break;
    case EKMSegmentLegPreset::Agile: ResolvedSettings = AgileDetails; break;
    default: ResolvedSettings = BalancedDetails; break;
    }
}

void FKMAnimNode_SegmentLeg::Initialize_AnyThread(const FAnimationInitializeContext& Context)
{
    FAnimNode_SkeletalControlBase::Initialize_AnyThread(Context);
    ResolveSettings();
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
    FootPlants.Reset(); BodyReactions.Reset(); OrganicSteps.Reset();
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
    if (!World) { SpineGround.Reset(); FootGround.Reset(); return; }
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

bool FKMAnimNode_SegmentLeg::IsHeavyIndependentTiming() const
{
    return Preset == EKMSegmentLegPreset::Heavy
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
    const bool bReset = OrganicSteps.Num() != Legs.Num() || OrganicPreset != Preset
        || bOrganicPreview != EnableTestWalking || bOrganicFrozen != bFreeze
        || bIsOrganicIndependent != bIndependent;
    if (bReset)
    {
        const bool bTimingChanged = bIsOrganicIndependent != bIndependent;
        OrganicSteps.Init(FOrganicStep(), Legs.Num());
        OrganicPreset = Preset;
        bOrganicPreview = EnableTestWalking;
        bOrganicFrozen = bFreeze;
        bIsOrganicIndependent = bIndependent;
        if (bTimingChanged == true || bIndependent == true)
        {
            // The existing world-space anchors belong to the previous phase
            // mode. Reacquire them once rather than inheriting stale contacts.
            for (FFootPlantState& plant : FootPlants)
            {
                plant.bValid = false;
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
        if (bReset || bFreeze)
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

        if (bIndependent == false)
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
    HeightOffsets.Init(0.0, TerrainBones.Num());
    SpineHeightValid.Init(0, TerrainBones.Num());
    FootHeights.Init(0.0, Legs.Num()); FootHeightValid.Init(0, Legs.Num());
    SpineRequests.Reset(); FootRequests.Reset(); SpineGround.Reset(); FootGround.Reset();
    FootPlants.Reset();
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
        SpineRequests.Reset(); FootRequests.Reset();
        FootDebugTargets.Reset(); FootDebugActual.Reset();
        SpineHeightValid.Reset(); FootHeightValid.Reset(); FootPlants.Reset(); BodyReactions.Reset(); OrganicSteps.Reset();
        ValidSpineHits = ValidFootHits = 0;
        DebugGroundIKFeet = 0;
        DebugGroundIKAlpha = 0.0;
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
    SolveBody(ScaledOutput, MeshWorld, OriginalBody, AdjustedBody, OutBoneTransforms);
    SolveLegs(ScaledOutput, MeshWorld, OriginalBody, AdjustedBody, OutBoneTransforms);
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
    for (int32 I = 0; I < N; ++I)
    {
        AdjustedBody[I] = OriginalBody[I];
        if (!ResolvedSettings.EnableSpineGroundAdaptation || (ValidSpineHits==0 && !SpineHeightValid.Contains(1))) continue;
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

void FKMAnimNode_SegmentLeg::SolveLegs(FComponentSpacePoseContext& Output, const FTransform& MeshWorld, const TArray<FTransform>& OriginalBody, const TArray<FTransform>& AdjustedBody, TArray<FBoneTransform>& OutBoneTransforms)
{
    auto GetAdjusted = [&](FCompactPoseBoneIndex Bone, FCompactPoseBoneIndex BodyBone)
    {
        const FTransform Original = Output.Pose.GetComponentSpaceTransform(Bone);
        const int32 Index = TerrainBones.IndexOfByKey(BodyBone);
        if (!ResolvedSettings.EnableSpineGroundAdaptation || Index == INDEX_NONE || (ValidSpineHits==0 && !SpineHeightValid.Contains(1))) return Original;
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
        BodyReactions.Reset();
        PreviousGaitPreset = Preset;
        bPreviousTestWalking = EnableTestWalking;
    }
    DebugPlantedFeet = 0;
    DebugGroundIKFeet = 0;
    DebugGroundIKAlpha = 0.0;
    DebugSeparatedPairs = 0;
    DebugRemainingOverlap = 0.0;
    if (ResolvedSettings.EnableFootGroundIK == false)
    {
        for (FFootPlantState& plant : FootPlants)
        {
            plant = FFootPlantState();
        }
    }
    struct FPendingLeg
    {
        TArray<FTransform, TInlineAllocator<8>> Solved;
        FVector Tip = FVector::ZeroVector;
        FVector Target = FVector::ZeroVector;
        FVector InitialTarget = FVector::ZeroVector;
        double Reach = 0.0;
        FVector Forward = FVector::ZeroVector;
        double JointCorridor = 0.0;
        bool bSolve = false;
        bool bGroundReachable = false;
        double GroundIKAlpha = 0.0;
        bool bPlanted = false;
        bool bReachReleased = false;
        bool bPlantMode = false;
        bool bSwing = false;
        double Support = 0.0;
        double Impact = 0.0;
        double SwingLift = 0.0;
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
            if (IsHeavyIndependentTiming() == true)
            {
                SampleHeavyTiming(Fallback, I);
                Fallback.Phase = WrapLegPhase(Fallback.Phase + Fallback.PhaseBias);
            }
        }
        const FOrganicStep& Step=OrganicSteps.IsValidIndex(I) ? OrganicSteps[I] : Fallback;
        const double Swing=Step.Swing;
        const double P=Step.Phase;
        const bool bSwing=P<Swing;
        const double T=bSwing ? GetSwingProgress(P/Swing, Step.HoverFraction) : (P-Swing)/(1.0-Swing);
        // Asymmetric release/fold/reach/plant envelopes, zero at contact.
        const double Lift=bSwing ? FMath::SmoothStep(0.0,0.30,T)*(1.0-FMath::SmoothStep(0.48,1.0,T)) : 0.0;
        const double Tuck=bSwing ? FMath::SmoothStep(0.0,0.22,T)*(1.0-FMath::SmoothStep(0.40,0.92,T)) : 0.0;
        const double ReachPhase=bSwing ? FMath::SmoothStep(0.12,0.92,T) : 1.0-T;
        const double GaitSweep=(2.0*ReachPhase-1.0)*WalkWeight;
        const bool bHeavyShape = Preset == EKMSegmentLegPreset::Heavy;
        // Swing travels from the previous rear endpoint to the new forward
        // endpoint; stance returns to the new rear endpoint. Thus a new
        // stride multiplier never jumps at release or landing.
        const double ShapeSweep = bHeavyShape
            ? (bSwing ? FMath::Lerp(-Step.PreviousStride, Step.Stride, ReachPhase)
                : (2.0*ReachPhase-1.0)*Step.Stride)*WalkWeight
            : GaitSweep;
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
        for (int32 Joint = 1; Joint < jointCount; ++Joint)
        {
            Reach += FVector::Dist(Input[Joint].GetTranslation(), Input[Joint + 1].GetTranslation());
        }
        Reach += FVector::Dist(Input[jointCount - 1].GetTranslation(), Input[jointCount].GetTranslation()) * FMath::Clamp(static_cast<double>(ResolvedSettings.TipLengthRatio), 0.1, 2.0);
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
        Work.Forward = Forward;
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
            FVector Planar = (BasePlanar + Forward * (ShapeSweep * FoldStyle * JointBias * 0.38)).GetSafeNormal();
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
            const double Angle = FMath::DegreesToRadians(FMath::Clamp(SampleLegProfile(Elevations, Joint - 1, jointCount) + Fold * SampleLegProfile(FoldSigns, Joint - 1, jointCount) + SampleLegProfile(SwingFold, Joint - 1, jointCount)*Lift*WalkWeight*FoldStyle*ShapeBend + SampleLegProfile(TuckBias, Joint - 1, jointCount)*Tuck*WalkWeight*FMath::Max(0.0,Step.Inward)*3.0, -85.0, 85.0));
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
            const double RequestedTravel = FMath::Clamp(static_cast<double>(ResolvedSettings.StrideLength)*Reach/100.0, 0.0, Reach*1.1);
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
            const bool bWantsPlant = ResolvedSettings.EnableFootGroundIK && !EnableTestWalking && WalkWeight > 0.5 && EffectiveMoveSpeed >= MinWalkSpeed;
            FFootPlantState& Plant = FootPlants[I];
            const FVector HipWorld = MeshWorld.TransformPosition(HipPositions[I]);
            const double WorldReach = Reach * MeshWorld.GetScale3D().GetAbsMax();
            const FVector UpWorld = MeshWorld.TransformVectorNoScale(Up).GetSafeNormal();
            const FVector Landing = MeshWorld.TransformPosition(RestTip + Forward*AppliedHalfTravel);
            const double cycleTravel = bHeavyShape
                ? (bSwing ? FMath::Lerp(-previousAppliedHalfTravel, AppliedHalfTravel, ReachPhase)
                    : (2.0*ReachPhase-1.0)*AppliedHalfTravel)*WalkWeight
                : GaitSweep*AppliedHalfTravel*(1.0+(Step.Stride-1.0)*Tuck);
            const FVector CycleTarget = MeshWorld.TransformPosition(RestTip + Forward*cycleTravel);
            // Swing follows a lateral arc; landing and stance remain unchanged.
            const double RestWidth=FMath::Max(0.0,FVector::DotProduct(RestTip-HipPositions[I],Lateral));
            const double Inward=FMath::Clamp(Step.Inward*Reach,-Reach*0.15,RestWidth*0.55);
            const FVector SwingOutWorld=MeshWorld.TransformVector(Lateral*(-Inward*Tuck*WalkWeight));
            // Trace a fresh prospective landing, or a reachable grounded anchor.
            // Never feed a solved/airborne IK target back into the next query.
            const bool bUseAnchor = bWantsPlant && bSwing == false && Plant.bValid && Plant.bSwing == false
                && Plant.bGroundReachable && FVector::Dist(MeshWorld.InverseTransformPosition(Plant.Anchor), HipPositions[I]) <= Reach;
            if (bWantsPlant && bSwing == false && Plant.bSwing == false && bUseAnchor == false)
            {
                Plant.bValid = false;
            }
            const FVector query = bWantsPlant ? (bUseAnchor ? Plant.Anchor : Landing) : CycleTarget;
            FootRequests[I] = query;
            FVector groundPoint = query;
            const bool bHit = ResolvedSettings.EnableFootGroundIK && HasGround(FootGround,I,query);
            if (bHit)
            {
                groundPoint.Z = FootGround[I].Point.Z + ResolvedSettings.FootGroundOffset;
            }
            // The trace range may extend well beyond the actual leg. Reject
            // unreachable support in component space (including mesh scale).
            const double reachLimit = Reach * (Plant.bGroundReachable ? 1.02 : 1.0);
            const bool bGround = bHit && Reach > UE_SMALL_NUMBER
                && FVector::DistSquared(MeshWorld.InverseTransformPosition(groundPoint), HipPositions[I]) <= FMath::Square(reachLimit);
            const bool bPlantMode = bWantsPlant && bGround;
            const bool bWasGrounded = Plant.bGroundReachable;
            Plant.bGroundReachable = bGround;
            if (bGround == false)
            {
                Plant.bValid = false;
            }
            const double blendTime = FMath::Clamp(static_cast<double>(ResolvedSettings.GroundIKBlendTime), 0.0, 1.0);
            const double blendStep = blendTime > UE_SMALL_NUMBER ? TerrainDt / blendTime : 1.0;
            const double alphaGoal = bGround ? 1.0 : 0.0;
            Plant.GroundIKAlpha = FMath::Clamp(Plant.GroundIKAlpha
                + FMath::Clamp(alphaGoal - Plant.GroundIKAlpha, -blendStep, blendStep), 0.0, 1.0);
            if (ResolvedSettings.EnableFootGroundIK == false)
            {
                Plant.GroundIKAlpha = 0.0;
            }
            FVector GroundTarget = bWantsPlant ? Landing : CycleTarget;
            if (bGround)
            {
                ++ValidFootHits;
                GroundTarget.Z = groundPoint.Z;
            }
            FVector TargetWorld = GroundTarget;
            if (bPlantMode)
            {
                // Invalidate stale anchors on teleport or when the leg is overstretched.
                if (Plant.bValid && FVector::Dist(HipWorld,Plant.LastTarget)>WorldReach*1.10) Plant.bValid=false;
                if (!Plant.bValid)
                {
                    Plant.Anchor = GroundTarget;
                    Plant.LastTarget = Plant.Anchor;
                    Plant.SwingStart = Plant.Anchor;
                    Plant.bSwing = bSwing;
                    Plant.bValid = true;
                }
                if (bSwing)
                {
                    if (!Plant.bSwing) Plant.SwingStart = Plant.LastTarget;
                    TargetWorld = FMath::Lerp(Plant.SwingStart, GroundTarget, FMath::SmoothStep(0.0,1.0,T));
                    TargetWorld += UpWorld * LiftHeight + SwingOutWorld;
                }
                else
                {
                    if (Plant.bSwing) Plant.Anchor = GroundTarget;
                    // Without a valid ground hit do not claim a planted contact.
                    if (FVector::Dist(MeshWorld.InverseTransformPosition(Plant.Anchor), HipPositions[I]) <= Reach*0.99)
                    {
                        TargetWorld = Plant.Anchor;
                        Work.bPlanted = !Plant.bSwing;
                    }
                    else
                    {
                        TargetWorld = FMath::Lerp(Plant.LastTarget,GroundTarget,FMath::Clamp(TerrainDt*12.0,0.0,1.0));
                        Plant.Anchor = TargetWorld;
                    }
                }
                Plant.bSwing = bSwing;
                Plant.LastTarget = TargetWorld;
            }
            else
            {
                Plant.bValid = false;
                TargetWorld += UpWorld*LiftHeight + SwingOutWorld;
            }
            // Blend the ground correction relative to the actual FK endpoint.
            // On a miss, fade the last correction in body space so an old
            // world anchor cannot pull a flying leg back toward the ground.
            Work.Tip = Tip;
            Work.Target = MeshWorld.InverseTransformPosition(TargetWorld);
            Work.bGroundReachable = bGround;
            Work.GroundIKAlpha = Plant.GroundIKAlpha;
            if (ResolvedSettings.EnableFootGroundIK)
            {
                if (bGround)
                {
                    const FVector correction = Body.InverseTransformVectorNoScale(Work.Target - Tip);
                    // Reacquisition starts from the previous fading correction.
                    // At full contact the solver follows the current target directly.
                    const double correctionBlend = (bWasGrounded && Plant.GroundIKAlpha >= 1.0)
                        ? 1.0 : FMath::Clamp(blendStep, 0.0, 1.0);
                    Plant.GroundCorrectionBodyLocal = FMath::Lerp(Plant.GroundCorrectionBodyLocal, correction, correctionBlend);
                }
                if (Plant.GroundIKAlpha <= UE_SMALL_NUMBER)
                {
                    Plant.GroundCorrectionBodyLocal = FVector::ZeroVector;
                }
                Work.Target = Tip + Body.TransformVectorNoScale(Plant.GroundCorrectionBodyLocal) * Plant.GroundIKAlpha;
                Work.bSolve = Plant.GroundIKAlpha > UE_SMALL_NUMBER;
                // Do not report a locked foot until the ground blend is complete.
                Work.bPlanted = Work.bPlanted && Plant.GroundIKAlpha >= 1.0;
                DebugGroundIKFeet += Work.bSolve ? 1 : 0;
                DebugGroundIKAlpha = FMath::Max(DebugGroundIKAlpha, Plant.GroundIKAlpha);
            }
            else
            {
                // Existing procedural walking IK when ground IK is disabled.
                Work.bSolve = true;
            }
            // Preview retains virtual support when terrain IK is disabled.
            // Airborne legs contribute no new ground support.
            const double Contact = ResolvedSettings.EnableFootGroundIK
                ? (bGround ? Plant.GroundIKAlpha : 0.0) : (EnableTestWalking ? 1.0 : 0.0);
            Work.Contact = Contact;
            Work.SwingLift = Lift;
            Work.LiftCapacity = FMath::Clamp(static_cast<double>(ResolvedSettings.StepHeight)*Reach/100.0,0.0,Reach*0.45)*HeightVariation*(bHeavyShape ? Step.Height : 1.0);
            // Runtime support is a grounded stance target, not a measured force.
            // A smooth loading envelope gives flat-ground motion as well.
            Work.Support = !bSwing ? Contact * FMath::SmoothStep(0.0,0.22,T)
                * (1.0-FMath::SmoothStep(0.72,1.0,T)) : 0.0;
            Work.Impact = !bSwing ? Contact * FMath::Exp(-T*9.0) * FMath::SmoothStep(0.0,0.06,T) : 0.0;
            Work.bPlantMode = bPlantMode;
            Work.bSwing = bSwing;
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
    if (BodyCount > 1)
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
                L.Roll=RollAmp*FMath::Clamp(Height/FMath::Max(HeightScale,1.0),-1.0,1.0)*Sign*GroundSupport;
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
            if (ResolvedSettings.EnableFootGroundIK && W.bGroundReachable == false)
            {
                W.Target=MovePoint(W.Target);
                W.InitialTarget=W.Target;
            }
            W.Forward=Q.RotateVector(W.Forward).GetSafeNormal();
            HipPositions[I]=MovePoint(HipPositions[I]); BodyPositions[I]=After.GetTranslation();
        }
    }
    auto ClampReach = [&](int32 I)
    {
        FPendingLeg& W = Pending[I];
        if (!W.bSolve) return;
        const double reachRatio = ResolvedSettings.EnableFootGroundIK
            ? FMath::Lerp(1.0, 0.98, W.GroundIKAlpha) : 0.98;
        const double R = FMath::Max(0.0, W.Reach * reachRatio);
        const FVector Before = W.Target;
        FVector D = W.Target - HipPositions[I];
        D.Z = FMath::Clamp(D.Z, -R, R);
        const double XYLimit = FMath::Sqrt(FMath::Max(0.0, R*R-D.Z*D.Z));
        const double XY = D.Size2D();
        if (XY > XYLimit && XY > UE_SMALL_NUMBER)
        { D.X *= XYLimit / XY; D.Y *= XYLimit / XY; }
        W.Target = HipPositions[I] + D;
        const double Correction = FVector::Dist(Before, W.Target);
        DebugFootReachCorrection = FMath::Max(DebugFootReachCorrection, Correction);
        // Release an unreachable planted anchor before separation, so the
        // other foot is not forced to compensate for an invalid contact.
        if (W.bPlanted && Correction > 0.5)
        {
            W.bPlanted = false;
            W.bReachReleased = true;
        }
    };
    for (int32 I=0; I<Pending.Num(); ++I) ClampReach(I);
    const double Separation = FMath::Clamp(static_cast<double>(ResolvedSettings.SeparationStrength),0.0,1.0);
    auto PairAxis = [&](int32 I, int32 J, FVector& Axis, double& MinGap)
    {
        if (!Pending[I].bSolve || !Pending[J].bSolve) return false;
        // Do not drag a fading or airborne leg through neighbour projection.
        if (ResolvedSettings.EnableFootGroundIK &&
            (!Pending[I].bGroundReachable || !Pending[J].bGroundReachable ||
             Pending[I].GroundIKAlpha < 1.0 || Pending[J].GroundIKAlpha < 1.0)) return false;
        FVector D = HipPositions[I]-HipPositions[J];
        D.Z = 0.0;
        const double Gap = D.Size();
        if (Gap <= UE_SMALL_NUMBER) return false;
        Axis = D / Gap;
        // Keep at least half of the actual local hip spacing. Scale with
        // compression rather than imposing a fixed maximum stride per foot.
        MinGap = Gap * 0.75 * Separation;
        return true;
    };
    // Alternating sweeps reduce head/tail bias. Protect planted contacts;
    // if both are planted, only reach safety can move them this frame.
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
            const double WA = A.bPlanted ? 0.0 : 1.0;
            const double WB = B.bPlanted ? 0.0 : 1.0;
            if (WA+WB <= 0.0) continue;
            A.Target += Axis*(Deficit*WA/(WA+WB));
            B.Target -= Axis*(Deficit*WB/(WA+WB));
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
    for (int32 I=0; I<Legs.Num(); ++I)
    {
        const FKMSegmentLegRuntime& Leg = Legs[I];
        FPendingLeg& Work = Pending[I];
        TArray<FTransform, TInlineAllocator<8>>& Solved = Work.Solved;
        const int32 jointCount = Solved.Num();
        if (jointCount < 2 || Leg.Bones.Num() != jointCount + 1) continue;
        if (Work.bSolve)
        {
            const FVector TargetWorld = MeshWorld.TransformPosition(Work.Target);
            FootDebugTargets[I] = TargetWorld;
            if (Work.bPlantMode && Work.GroundIKAlpha >= 1.0)
            {
                FFootPlantState& Plant = FootPlants[I];
                Plant.LastTarget = TargetWorld;
                if (!Work.bSwing)
                {
                    // Commit corrected landing once; do not drag a valid anchor
                    // along with the body during normal stance.
                    if (Work.bReachReleased) Plant.bValid = false;
                    else if (!Work.bPlanted) Plant.Anchor = TargetWorld;
                    else if (FVector::DistSquared(Work.InitialTarget,Work.Target)>0.25)
                        Plant.bValid = false;
                    else ++DebugPlantedFeet;
                }
            }
            else if (ResolvedSettings.EnableFootGroundIK == false)
            {
                FootRequests[I].X = TargetWorld.X;
                FootRequests[I].Y = TargetWorld.Y;
            }
            SolveLegIK(Solved, Work.Tip, Work.Target, Work.Forward, Work.JointCorridor);
            DebugIKError = FMath::Max(DebugIKError,FVector::Dist(Work.Tip,Work.Target));
        }
        const double DebugTipLength = FVector::Dist(Solved[jointCount - 2].GetTranslation(),Solved.Last().GetTranslation()) * FMath::Clamp(static_cast<double>(ResolvedSettings.TipLengthRatio),0.1,2.0);
        FootDebugActual[I] = MeshWorld.TransformPosition(Solved.Last().GetTranslation()+Solved.Last().TransformVectorNoScale(Leg.TerminalAxisLocal).GetSafeNormal()*DebugTipLength);
        if (Work.bSolve == false)
        {
            // No contact and no residual correction: exactly the FK pose.
            // Keep the prospective query alive for automatic reacquisition.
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
        1.0 - GetSwingFraction(ResolvedSettings), ResolvedSettings.BodyWaveCycles, ResolvedSettings.LegExtensionRatio);
    Line += FString::Printf(TEXT(" [Alternating %s SidePhase %.1f deg RefSpeed %.1f MaxHz %.2f Cycle %.3fs]"),
        IsHeavyIndependentTiming() ? TEXT("SOFT") : (ResolvedSettings.StrictAlternatingGait ? TEXT("ON") : TEXT("OFF")),
        ResolvedSettings.StrictAlternatingGait ? 180.0 : static_cast<double>(ResolvedSettings.LeftRightPhaseOffset),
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
    Line += TEXT(" [FootTrajectory CCD]");
    Line += FString::Printf(TEXT(" [Planted %d/%d]"), DebugPlantedFeet, Legs.Num());
    int32 Counts[6]={};
    for (const FOrganicStep& S : OrganicSteps) ++Counts[static_cast<int32>(S.Stage)];
    Line += FString::Printf(TEXT(" [Organic Release %d Fold %d Reach %d Plant %d Load %d Push %d]"), Counts[0],Counts[1],Counts[2],Counts[3],Counts[4],Counts[5]);
    Line += FString::Printf(TEXT(" [Separation ConflictingPairs %d RemainingGapError %.1f]"), DebugSeparatedPairs, DebugRemainingOverlap);
    Line += FString::Printf(TEXT(" [Body Dynamics DesiredBobCS %.1f AppliedBobCS %.1f DesiredRoll %.1f Roll %.1f FootHeightDifferenceCS %.1f]"), DebugDesiredBob, DebugBodyBob, DebugDesiredRoll, DebugBodyRoll, DebugFootHeightDifference);
    Line += FString::Printf(TEXT(" [SupportBob Drive %.2f Amplitude %.1f Response %.2f FootReachCorrectionCS %.1f]"), DebugSupportDrive, ResolvedSettings.BobAmplitude, ResolvedSettings.BobResponseTime, DebugFootReachCorrection);
    DebugData.AddDebugItem(Line);
    ComponentPose.GatherDebugData(DebugData);
}
