#pragma once

#include "CoreMinimal.h"
#include "Engine/EngineTypes.h"
#include "BoneControllers/AnimNode_SkeletalControlBase.h"
#include "KMAnimNode_SegmentLeg.generated.h"

class USkeletalMeshComponent;

// V4.01: immutable game-thread terrain probe consumed by the pose solver.
// GuideDistance is signed horizontal arc distance from the sampled head.
struct FKMSegmentSurfaceProbe
{
    FVector Guide = FVector::ZeroVector;
    double GuideDistance = 0.0;
    double GroundZ = 0.0;
    bool bHit = false;
};

// Runtime cache only. Joint 0 is the fixed leg root; the remaining joints are articulated.
struct FKMSegmentLegRuntime
{
    int32 PairIndex = 0;
    bool bLeft = false;
    FCompactPoseBoneIndex Body = FCompactPoseBoneIndex(INDEX_NONE);
    TArray<FCompactPoseBoneIndex> Bones;
    TArray<FVector> PlanarDirectionsBodyLocal;
    FVector UpBodyLocal = FVector::UpVector;
    TArray<int32> ReferenceHandedness;
    FVector TerminalAxisLocal = FVector::ForwardVector;
    double BodyDistanceAlpha = 0.0; // Reference spine arc length, normalized head to tail.
    FVector RefHip = FVector::ZeroVector;
    int32 Opposite = INDEX_NONE; // same segment, opposite side
    int32 Neighbors[2] = {INDEX_NONE, INDEX_NONE};
    double RefGap[2] = {0.0, 0.0};
};

UENUM(BlueprintType)
enum class EKMSegmentLegPreset : uint8
{
    Balanced, Heavy, Crawling, Agile UMETA(DisplayName="Predatory")
};

USTRUCT(BlueprintType)
struct KMGAME_API FKMSegmentLegSettings
{
    GENERATED_BODY()

    UPROPERTY(EditAnywhere, Category="Body")
    bool EnableSpineGroundAdaptation = true;
    UPROPERTY(EditAnywhere, Category="Body", meta=(ClampMin="0.1", ClampMax="1"))
    float LegExtensionRatio = 0.60f;
    UPROPERTY(EditAnywhere, Category="Body")
    float BodyHeightOffset = 0.f;
    UPROPERTY(EditAnywhere, Category="Body")
    float HeadHeightOffset = 0.f;
    UPROPERTY(EditAnywhere, Category="Body")
    float TailHeightOffset = 0.f;
    UPROPERTY(EditAnywhere, AdvancedDisplay, Category="Body", meta=(ClampMin="0"))
    float GroundHeightSmoothTime = 0.15f;
    UPROPERTY(EditAnywhere, Category="Body", meta=(ClampMin="0", ClampMax="85"))
    float MaxSpinePitch = 20.f;
    UPROPERTY(EditAnywhere, AdvancedDisplay, Category="Body", meta=(ClampMin="0", ClampMax="85"))
    float MaxSpinePitchChange = 12.f;
    UPROPERTY(EditAnywhere, AdvancedDisplay, Category="Body", meta=(ClampMin="0"))
    float MaxHeightAdjustment = 100.f;
    UPROPERTY(EditAnywhere, AdvancedDisplay, Category="Body", meta=(ClampMin="0", ClampMax="1"))
    float SpineHeightSmoothing = 0.8f;
    UPROPERTY(EditAnywhere, Category="Body", meta=(ClampMin="0", ClampMax="2"))
    float BodyDynamicsStrength = 1.f;
    // Maximum support-driven vertical offset, in component-space cm.
    UPROPERTY(EditAnywhere, Category="Body", meta=(ClampMin="0", ClampMax="100"))
    float BobAmplitude = 15.f;
    UPROPERTY(EditAnywhere, AdvancedDisplay, Category="Body", meta=(ClampMin="0.04", ClampMax="1"))
    float BobResponseTime = 0.16f;
    UPROPERTY(EditAnywhere, Category="Body", meta=(ClampMin="0", ClampMax="35"))
    float MaxRollAngle = 9.f;
    // Add subtle roll toward the loaded stance side. Zero retains legacy roll.
    UPROPERTY(EditAnywhere, AdvancedDisplay, Category="Body", meta=(ClampMin="0", ClampMax="1"))
    float GroundLoadRollWeight = 0.25f;
    // Uniform scale about leg root, including hip offset and articulated bones.
    UPROPERTY(EditAnywhere, Category="Shape", meta=(DisplayName="Leg Scale", ClampMin="0.1", ClampMax="2.0", UIMin="0.4", UIMax="1.5"))
    float LegLengthScale = 1.f;
    // Serialized for compatibility only; independent thickness is disabled
    // until mirrored skinning is verified. No additional exposed controls.
    UPROPERTY()
    bool EnableNonUniformLegScale = false;
    UPROPERTY()
    float LegThicknessScale = 1.f;
    UPROPERTY(EditAnywhere, Category="Shape", meta=(ClampMin="-85", ClampMax="85"))
    float UpperElevation = 5.f;
    UPROPERTY(EditAnywhere, Category="Shape", meta=(ClampMin="-85", ClampMax="85"))
    float MiddleElevation = -15.f;
    UPROPERTY(EditAnywhere, Category="Shape", meta=(ClampMin="-85", ClampMax="85"))
    float LowerElevation = -35.f;
    UPROPERTY(EditAnywhere, Category="Shape", meta=(ClampMin="-85", ClampMax="85"))
    float TipElevation = -60.f;
    UPROPERTY(EditAnywhere, Category="Shape", meta=(ClampMin="-45", ClampMax="45"))
    float BaseSweepAngle = 10.f;
    UPROPERTY(EditAnywhere, Category="Shape", meta=(ClampMin="0", ClampMax="30"))
    float TipSweepAngle = 8.f;
    UPROPERTY(EditAnywhere, Category="Walking")
    bool EnableWalking = true;
    UPROPERTY(EditAnywhere, Category="Walking", meta=(ClampMin="1.0"))
    float ReferenceMoveSpeed = 600.f;
    // Complete cycles per second at ReferenceMoveSpeed (not steps across both feet).
    UPROPERTY(EditAnywhere, Category="Walking", meta=(ClampMin="0.0"))
    float WalkFrequency = 3.5f;
    // Cap high-speed cadence; the speed ratio remains continuous below the cap.
    UPROPERTY(EditAnywhere, Category="Walking", meta=(ClampMin="0.1", ClampMax="20.0"))
    float MaxWalkFrequency = 6.f;
    // Master gait variation multiplier. 1 preserves the authored V3.22
    // shape, timing and segment spread; 0 removes their variation.
    UPROPERTY(EditAnywhere, Category="Walking", meta=(ClampMin="0.0", ClampMax="1.0"))
    float GaitVariation = 1.f;
    // V3.30: target active gait fraction. In dynamic participation mode,
    // neighboring legs exchange roles without fixed groups. 1 = ordinary gait.
    UPROPERTY(EditAnywhere, Category="Walking", meta=(ClampMin="0.16", ClampMax="1.0", EditCondition="HeavyCoordinatedTiming"))
    float LegParticipationRatio = 1.f;
    // V3.31: pose-only polish for already resting same-side neighbors.
    // Does not select resting legs, change phase, or share a world anchor.
    UPROPERTY(EditAnywhere, Category="Walking", meta=(EditCondition="HeavyCoordinatedTiming && EnableSharedFootprints"))
    bool bIsRestClusteringEnabled = true;
    UPROPERTY(EditAnywhere, Category="Walking", meta=(ClampMin="0.0", ClampMax="1.0", EditCondition="HeavyCoordinatedTiming && EnableSharedFootprints && bIsRestClusteringEnabled"))
    float RestClusterStrength = 0.85f;
    // Longitudinal foot spacing as a fraction of current neighboring hip spacing.
    UPROPERTY(EditAnywhere, Category="Walking", meta=(ClampMin="0.10", ClampMax="1.0", EditCondition="HeavyCoordinatedTiming && EnableSharedFootprints && bIsRestClusteringEnabled"))
    float RestClusterSpacingRatio = 0.15f;
    // Approximate 95% settling time (seconds); existing wake blend releases the offset.
    UPROPERTY(EditAnywhere, AdvancedDisplay, Category="Walking", meta=(ClampMin="0.03", ClampMax="0.30", EditCondition="HeavyCoordinatedTiming && EnableSharedFootprints && bIsRestClusteringEnabled"))
    float RestClusterBlendTime = 0.08f;
    // V3.33: time the visual cluster independently of nominal toe-off.
    // OFF restores V3.31 clustering and ordinary gait participation.
    UPROPERTY(EditAnywhere, Category="Walking", meta=(EditCondition="HeavyCoordinatedTiming && EnableSharedFootprints && bIsRestClusteringEnabled"))
    bool bIsRestClusterTimedReleaseEnabled = true;
    // Real elapsed time from cluster formation onset to the first visual release.
    // Formation blend is included in this time, never added after it.
    // Natural/urgent wake can happen earlier; not a forced stance lock.
    UPROPERTY(EditAnywhere, Category="Walking", meta=(ClampMin="0.0", ClampMax="0.50", EditCondition="HeavyCoordinatedTiming && EnableSharedFootprints && bIsRestClusteringEnabled && bIsRestClusterTimedReleaseEnabled"))
    float RestClusterHoldMinTime = 0.08f;
    UPROPERTY(EditAnywhere, Category="Walking", meta=(ClampMin="0.0", ClampMax="0.50", EditCondition="HeavyCoordinatedTiming && EnableSharedFootprints && bIsRestClusteringEnabled && bIsRestClusterTimedReleaseEnabled"))
    float RestClusterHoldMaxTime = 0.15f;
    // Visual release stagger per member, and minimum ordinary wake spacing.
    UPROPERTY(EditAnywhere, Category="Walking", meta=(ClampMin="0.0", ClampMax="0.20", EditCondition="HeavyCoordinatedTiming && EnableSharedFootprints && bIsRestClusteringEnabled && bIsRestClusterTimedReleaseEnabled"))
    float RestClusterReleaseInterval = 0.04f;
    // Exact-duration fade of the cluster offset once its visual timer expires.
    UPROPERTY(EditAnywhere, Category="Walking", meta=(ClampMin="0.01", ClampMax="0.20", EditCondition="HeavyCoordinatedTiming && EnableSharedFootprints && bIsRestClusteringEnabled && bIsRestClusterTimedReleaseEnabled"))
    float RestClusterReleaseBlendTime = 0.04f;
    // V3.34: release actual participation rest on a neighboring foot
    // encounter or timeout. OFF keeps the V3.33 visual-only release policy.
    UPROPERTY(EditAnywhere, Category="Walking", meta=(EditCondition="HeavyCoordinatedTiming && EnableSharedFootprints && bIsRestClusteringEnabled && bIsRestClusterTimedReleaseEnabled"))
    bool bIsRestHandoffEnabled = true;
    // Actual endpoint distance, relative to neighboring hip spacing.
    UPROPERTY(EditAnywhere, Category="Walking", meta=(ClampMin="0.10", ClampMax="0.80", EditCondition="bIsRestHandoffEnabled && bIsRestClusterTimedReleaseEnabled"))
    float RestEncounterDistanceRatio = 0.45f;
    // Fallback for any resting leg, including an isolated singleton.
    UPROPERTY(EditAnywhere, Category="Walking", meta=(ClampMin="0.05", ClampMax="1.0", EditCondition="bIsRestHandoffEnabled && bIsRestClusterTimedReleaseEnabled"))
    float RestMaxHoldTime = 0.35f;
    // V3.35: an additional actual-foot distance budget for participation rest.
    // OFF preserves the V3.34 encounter/timeout scheduler.
    UPROPERTY(EditAnywhere, Category="Walking", meta=(EditCondition="bIsRestHandoffEnabled && bIsRestClusterTimedReleaseEnabled"))
    bool bIsRestSlipReleaseEnabled = true;
    // Accumulated horizontal solved-foot travel, normalized by the hip gap
    // captured at rest onset. Intentional cluster formation is discounted.
    // A smaller ratio requests earlier wake, not a hard world-space lock.
    UPROPERTY(EditAnywhere, Category="Walking", meta=(ClampMin="0.10", ClampMax="1.50", EditCondition="bIsRestSlipReleaseEnabled && bIsRestHandoffEnabled && bIsRestClusterTimedReleaseEnabled"))
    float RestSlipDistanceRatio = 0.60f;
    // A local recovery arc from the captured rest pose into the ongoing gait.
    UPROPERTY(EditAnywhere, Category="Walking", meta=(ClampMin="0.04", ClampMax="0.20", EditCondition="bIsRestHandoffEnabled && bIsRestClusterTimedReleaseEnabled"))
    float RestWakeSwingTime = 0.10f;
    UPROPERTY(EditAnywhere, Category="Walking", meta=(ClampMin="0.10", ClampMax="1.50", EditCondition="bIsRestHandoffEnabled && bIsRestClusterTimedReleaseEnabled"))
    float RestWakeLiftScale = 0.85f;
    // Deterministic test gait: exact half-cycle side offset, equal swing/stance,
    // generic organic variation disabled. Heavy independent timing overrides this lock.
    UPROPERTY(EditAnywhere, AdvancedDisplay, Category="Walking")
    bool StrictAlternatingGait = true;
    // Heavy only: independent shape variety, even with strict phase locking.
    // 0 = uniform V3.11 style, 1 = authored Heavy stride/lift/bend ranges.
    UPROPERTY(EditAnywhere, AdvancedDisplay, Category="Walking", meta=(ClampMin="0.0", ClampMax="1.0"))
    float HeavyStepVariationStrength = 1.f;
    // Heavy only: bounded phase variation around a shared traveling wave.
    // OFF allows the legacy V3.13 independent timing option below.
    UPROPERTY(EditAnywhere, AdvancedDisplay, Category="Walking")
    bool HeavyCoordinatedTiming = true;
    // Default direction is tail to head, independently of legacy wave direction.
    UPROPERTY(EditAnywhere, AdvancedDisplay, Category="Walking", meta=(EditCondition="HeavyCoordinatedTiming"))
    bool HeavyTailToHeadWave = true;
    // Per-pair phase progression, independent of physical spine spacing.
    UPROPERTY(EditAnywhere, AdvancedDisplay, Category="Walking", meta=(EditCondition="HeavyCoordinatedTiming"))
    bool EnableAlternatingSegmentGait = true;
    UPROPERTY(EditAnywhere, Category="Walking", meta=(ClampMin="0.0", ClampMax="1.0", EditCondition="HeavyCoordinatedTiming && EnableAlternatingSegmentGait"))
    float SegmentPhaseOffset = 0.50f;
    // Bounded deterministic phase spread; existing per-cycle jitter is retained.
    UPROPERTY(EditAnywhere, AdvancedDisplay, Category="Walking", meta=(ClampMin="0.0", ClampMax="0.20", EditCondition="HeavyCoordinatedTiming && EnableAlternatingSegmentGait"))
    float SegmentPhaseVariation = 0.08f;
    // Duty factor at ReferenceMoveSpeed and at twice that speed.
    UPROPERTY(EditAnywhere, Category="Walking", meta=(DisplayName="Stance Ratio (Heavy)", ClampMin="0.10", ClampMax="0.60", EditCondition="HeavyCoordinatedTiming"))
    float HeavyWalkStanceRatio = 0.42f;
    UPROPERTY(EditAnywhere, AdvancedDisplay, Category="Walking", meta=(ClampMin="0.10", ClampMax="0.60", EditCondition="HeavyCoordinatedTiming"))
    float HeavyFastStanceRatio = 0.25f;
    // Heavy coordinated gait: match nominal stride to speed and stance time.
    // StrideLength and geometric spacing/reach remain upper bounds.
    UPROPERTY(EditAnywhere, AdvancedDisplay, Category="Walking", meta=(EditCondition="HeavyCoordinatedTiming"))
    bool VelocityDrivenStride = true;
    // Continuous release, recovery and touchdown shape (0 = legacy reach).
    UPROPERTY(EditAnywhere, AdvancedDisplay, Category="Walking", meta=(ClampMin="0", ClampMax="1", EditCondition="HeavyCoordinatedTiming"))
    float RecoverySmoothness = 0.75f;
    // Fraction of the airborne phase used to transition out of push-off.
    UPROPERTY(EditAnywhere, AdvancedDisplay, Category="Walking", meta=(ClampMin="0.10", ClampMax="0.45", EditCondition="HeavyCoordinatedTiming"))
    float ToeOffFraction = 0.24f;
    // Late-stance FK bend preference; never changes the planted endpoint.
    UPROPERTY(EditAnywhere, AdvancedDisplay, Category="Walking", meta=(ClampMin="0", ClampMax="1", EditCondition="HeavyCoordinatedTiming"))
    float PushOffStrength = 0.6f;
    // Runtime, ground-IK Heavy coordinated gait only. Individual legs may
    // release ahead of the nominal wave when the stance approaches full reach.
    UPROPERTY()
    bool AdaptiveFootRelease = false;
    UPROPERTY()
    float ReleaseReachRatio = 0.88f;
    UPROPERTY()
    float ReleasePredictionTime = 0.04f;
    // Soft contact-time goal, overridden by a geometrically urgent release.
    UPROPERTY()
    float MinimumStanceTime = 0.06f;
    // Maximum trailing distance along the actual segment travel direction,
    // expressed as a fraction of the physical chain reach.
    UPROPERTY()
    float MaxRearLagRatio = 0.30f;
    // Maximum per-leg forward recovery speed / normal swing-rate multiplier.
    UPROPERTY()
    float RecoveryCatchUpSpeed = 1.8f;
    UPROPERTY()
    bool AdaptiveSwingDuration = false;
    UPROPERTY()
    bool EmergencyRearRelease = false;
    // Legacy V3.13 mode. OFF (with coordinated timing OFF) restores V3.12.
    UPROPERTY(EditAnywhere, AdvancedDisplay, Category="Walking", meta=(EditCondition="!HeavyCoordinatedTiming"))
    bool HeavyIndependentTiming = true;
    // Coordinated: 0 = regular wave; 1 = bounded timing/duty variation.
    // Independent: 0 = V3.12 timing; 1 = V3.13 independent variation.
    UPROPERTY(EditAnywhere, AdvancedDisplay, Category="Walking", meta=(ClampMin="0.0", ClampMax="1.0", EditCondition="HeavyCoordinatedTiming || HeavyIndependentTiming"))
    float HeavyTimingVariation = 1.f;
    // Soft phase attraction, never a phase reset. 0 = free-running local clocks.
    UPROPERTY(EditAnywhere, AdvancedDisplay, Category="Walking", meta=(ClampMin="0.0", ClampMax="1.0", EditCondition="!HeavyCoordinatedTiming && HeavyIndependentTiming"))
    float HeavyPhaseCoupling = 0.25f;
    UPROPERTY(EditAnywhere, Category="Walking", meta=(ClampMin="0"))
    float StrideLength = 65.f;
    UPROPERTY(EditAnywhere, Category="Walking", meta=(ClampMin="0"))
    float StepHeight = 18.f;
    UPROPERTY(EditAnywhere, AdvancedDisplay, Category="Walking", meta=(ClampMin="0.1", ClampMax="0.95", EditCondition="!StrictAlternatingGait"))
    float StanceRatio = 0.5f;
    UPROPERTY(EditAnywhere, AdvancedDisplay, Category="Walking", meta=(ClampMin="0.1", ClampMax="6.0"))
    float BodyWaveCycles = 1.5f;
    UPROPERTY(EditAnywhere, AdvancedDisplay, Category="Walking", meta=(EditCondition="!StrictAlternatingGait"))
    float LeftRightPhaseOffset = 180.f;
    UPROPERTY(EditAnywhere, AdvancedDisplay, Category="Walking")
    bool WaveHeadToTail = true;
    UPROPERTY(EditAnywhere, AdvancedDisplay, Category="Walking", meta=(ClampMin="0", ClampMax="1"))
    float OrganicStrength = 0.15f;
    UPROPERTY(EditAnywhere, Category="Foot IK")
    bool EnableFootGroundIK = true;
    // V3.27: stance-only world constraint, independent of the gait clock.
    UPROPERTY(EditAnywhere, Category="Foot IK", meta=(EditCondition="EnableFootGroundIK"))
    bool EnableFootLock = true;
    // V3.30: dynamic local gait participation. No shared XY target and
    // no fixed group size. Retain the property name for existing assets.
    UPROPERTY(EditAnywhere, Category="Foot IK", meta=(EditCondition="HeavyCoordinatedTiming"))
    bool EnableSharedFootprints = false;
    // Maximum distance from the predicted normal landing, in leg reach units.
    UPROPERTY()
    float SharedFootprintSearchRatio = 0.85f;
    UPROPERTY()
    float SharedFootprintMaxAge = 2.f;
    // Legacy fixed group size, retained only for serialized settings.
    UPROPERTY()
    int32 SharedFootprintLegCount = 3;
    // Legacy footprint radius; retained for existing serialized settings.
    UPROPERTY()
    float FootprintClusterRadius = 6.f;
    UPROPERTY()
    float FootprintReuseProbability = 0.85f;
    UPROPERTY()
    bool AllowClusterOverlap = false;
    // Per-leg transition from FK to reachable ground IK, in seconds.
    UPROPERTY(EditAnywhere, AdvancedDisplay, Category="Foot IK", meta=(ClampMin="0", ClampMax="1"))
    float GroundIKBlendTime = 0.15f;
    // Retain a world anchor through brief asynchronous trace gaps.
    UPROPERTY()
    float FootLockGroundGraceTime = 0.10f;
    // Finish interrupted swings without snapping when movement stops.
    UPROPERTY()
    float FootLandingBlendTime = 0.12f;
    // Smooth reacquisition after losing support or exceeding physical reach.
    UPROPERTY()
    float FootReplantBlendTime = 0.18f;
    // Soft reach budget for the swing phase; preserves a bend within physical reach.
    UPROPERTY(EditAnywhere, AdvancedDisplay, Category="Foot IK", meta=(ClampMin="0.70", ClampMax="1.0"))
    float SwingReachRatio = 0.94f;
    // Endpoint-priority FABRIK iterations for an actual grounded stance.
    UPROPERTY()
    int32 FootLockIKIterations = 24;
    UPROPERTY(EditAnywhere, Category="Foot IK")
    float FootGroundOffset = 2.f;
    UPROPERTY(EditAnywhere, AdvancedDisplay, Category="Foot IK", meta=(ClampMin="0"))
    float FootClearance = 5.f;
    UPROPERTY(EditAnywhere, Category="Foot IK", meta=(ClampMin="0", ClampMax="1"))
    float SeparationStrength = 1.f;
    UPROPERTY(EditAnywhere, Category="Foot IK", meta=(ClampMin="0.1", ClampMax="2"))
    float TipLengthRatio = 1.f;
    UPROPERTY(EditAnywhere, AdvancedDisplay, Category="Foot IK", meta=(ClampMin="1", ClampMax="16"))
    int32 IKIterations = 8;
    UPROPERTY(EditAnywhere, Category="Terrain Query", meta=(ClampMin="0"))
    float GroundTraceUp = 150.f;
    UPROPERTY(EditAnywhere, Category="Terrain Query", meta=(ClampMin="0"))
    float GroundTraceDown = 300.f;
    UPROPERTY(EditAnywhere, Category="Terrain Query", meta=(ClampMin="0"))
    float GroundSampleMaxXYError = 80.f;
    UPROPERTY(EditAnywhere, Category="Terrain Query", meta=(ClampMin="0", ClampMax="1"))
    float MinGroundNormalZ = 0.5f;
    UPROPERTY(EditAnywhere, Category="Terrain Query", meta=(ClampMin="1"))
    float TerrainTraceFrequency = 60.f;
    UPROPERTY(EditAnywhere, Category="Terrain Query")
    TEnumAsByte<ECollisionChannel> GroundTraceChannel = ECC_Visibility;
};

USTRUCT(BlueprintInternalUseOnly)
struct KMGAME_API FKMAnimNode_SegmentLeg : public FAnimNode_SkeletalControlBase
{
    GENERATED_BODY()

    FKMAnimNode_SegmentLeg();

    UPROPERTY(EditAnywhere, Category="Settings", meta=(PinHiddenByDefault))
    EKMSegmentLegPreset Preset = EKMSegmentLegPreset::Balanced;

    UPROPERTY(EditAnywhere, Category="Settings", meta=(PinHiddenByDefault))
    bool EnableDetailTuning = false;

    UPROPERTY(EditAnywhere, Category="Settings", meta=(PinHiddenByDefault, DisplayName="Balanced Detail Settings", EditCondition="EnableDetailTuning && Preset == EKMSegmentLegPreset::Balanced", EditConditionHides))
    FKMSegmentLegSettings BalancedDetails;

    UPROPERTY(EditAnywhere, Category="Settings", meta=(PinHiddenByDefault, DisplayName="Heavy Detail Settings", EditCondition="EnableDetailTuning && Preset == EKMSegmentLegPreset::Heavy", EditConditionHides))
    FKMSegmentLegSettings HeavyDetails;

    UPROPERTY(EditAnywhere, Category="Settings", meta=(PinHiddenByDefault, DisplayName="Crawling Detail Settings", EditCondition="EnableDetailTuning && Preset == EKMSegmentLegPreset::Crawling", EditConditionHides))
    FKMSegmentLegSettings CrawlingDetails;

    UPROPERTY(EditAnywhere, Category="Settings", meta=(PinHiddenByDefault, DisplayName="Predatory Detail Settings", EditCondition="EnableDetailTuning && Preset == EKMSegmentLegPreset::Agile", EditConditionHides))
    FKMSegmentLegSettings AgileDetails;

    // Skeleton configuration is independent of locomotion style.
    UPROPERTY(EditAnywhere, Category="Skeleton", meta=(EditCondition="EnableDetailTuning", EditConditionHides, ClampMin="1", ClampMax="64"))
    int32 LegPairCount = 15;

    // Numbered articulated bones per leg, excluding leg_XX_root_l/r.
    // 3 = root + 01 through 03 (current Gummadi); 4 = legacy rig.
    UPROPERTY(EditAnywhere, Category="Skeleton", meta=(DisplayName="Leg Joint Count (Excluding Root)", ClampMin="2", ClampMax="8", NeverAsPin))
    int32 LegJointCount = 3;
    UPROPERTY(EditAnywhere, Category="Skeleton", meta=(EditCondition="EnableDetailTuning", EditConditionHides))
    FVector ReferenceUp = FVector::UpVector;

    // V4.01: opt-in body path above an obstacle. The movement component
    // still owns actor motion/collision. Wall and ceiling contacts are later.
    UPROPERTY(EditAnywhere, Category="Surface Traversal", meta=(PinHiddenByDefault))
    bool bIsSurfaceTraversalEnabled = false;
    // First milestone: inspect the spine without the procedural leg solver.
    UPROPERTY(EditAnywhere, Category="Surface Traversal", meta=(EditCondition="bIsSurfaceTraversalEnabled"))
    bool bIsSurfaceBodyOnly = true;
    UPROPERTY(EditAnywhere, Category="Surface Traversal", meta=(ClampMin="5", ClampMax="100", EditCondition="bIsSurfaceTraversalEnabled"))
    float SurfaceProbeSpacing = 25.f;
    UPROPERTY(EditAnywhere, Category="Surface Traversal", meta=(ClampMin="50", ClampMax="2000", EditCondition="bIsSurfaceTraversalEnabled"))
    float SurfaceLookAhead = 450.f;
    UPROPERTY(EditAnywhere, Category="Surface Traversal", meta=(ClampMin="50", ClampMax="3000", EditCondition="bIsSurfaceTraversalEnabled"))
    float SurfaceProbeUp = 600.f;
    UPROPERTY(EditAnywhere, Category="Surface Traversal", meta=(ClampMin="50", ClampMax="3000", EditCondition="bIsSurfaceTraversalEnabled"))
    float SurfaceProbeDown = 600.f;
    // Offset the raised portion before/after the detected ledge.
    UPROPERTY(EditAnywhere, Category="Surface Traversal", meta=(ClampMin="0", ClampMax="300", EditCondition="bIsSurfaceTraversalEnabled"))
    float SurfaceEdgeMargin = 35.f;
    // This is an overhead ramp for V4.01, not yet vertical face adhesion.
    UPROPERTY(EditAnywhere, Category="Surface Traversal", meta=(ClampMin="15", ClampMax="75", EditCondition="bIsSurfaceTraversalEnabled"))
    float SurfaceRampAngle = 55.f;
    // 0 uses the existing average leg-supported body clearance.
    UPROPERTY(EditAnywhere, Category="Surface Traversal", meta=(ClampMin="0", ClampMax="1000", EditCondition="bIsSurfaceTraversalEnabled"))
    float SurfaceBodyClearanceOverride = 0.f;
    UPROPERTY(EditAnywhere, AdvancedDisplay, Category="Surface Traversal", meta=(ClampMin="5", ClampMax="60", EditCondition="bIsSurfaceTraversalEnabled"))
    float SurfaceProbeFrequency = 30.f;
    UPROPERTY(EditAnywhere, AdvancedDisplay, Category="Surface Traversal", meta=(ClampMin="10", ClampMax="300", EditCondition="bIsSurfaceTraversalEnabled"))
    float SurfaceMaxProfileError = 80.f;

    UPROPERTY(EditAnywhere, Category="Debug", meta=(PinHiddenByDefault))
    bool DrawDebug = false;
    // Diagnostic: bypass body adaptation, FK and IK. Only root scale is emitted.
    UPROPERTY(EditAnywhere, Category="Debug", meta=(PinHiddenByDefault))
    bool RootScaleOnly = false;
    UPROPERTY(EditAnywhere, Category="Debug", meta=(PinHiddenByDefault))
    bool EnableTestWalking = false;
    UPROPERTY(EditAnywhere, Category="Debug", meta=(PinHiddenByDefault, EditCondition="EnableTestWalking", EditConditionHides, ClampMin="0"))
    float TestVelocity = 600.f;
    UPROPERTY(EditAnywhere, Category="Debug", meta=(PinHiddenByDefault, EditCondition="EnableTestWalking", EditConditionHides))
    bool FreezeWalkingPhase = false;
    UPROPERTY(EditAnywhere, Category="Debug", meta=(PinHiddenByDefault, EditCondition="EnableTestWalking && FreezeWalkingPhase", EditConditionHides, ClampMin="0", ClampMax="1"))
    float TestWalkingPhase = 0.f;

    virtual void Initialize_AnyThread(const FAnimationInitializeContext& Context) override;
    virtual bool HasPreUpdate() const override;
    virtual void PreUpdate(const UAnimInstance* AnimInstance) override;
    virtual void GatherDebugData(FNodeDebugData& DebugData) override;

protected:
    virtual void UpdateInternal(const FAnimationUpdateContext& Context) override;
    virtual void InitializeBoneReferences(const FBoneContainer& RequiredBones) override;
    virtual bool IsValidToEvaluate(const USkeleton* Skeleton, const FBoneContainer& RequiredBones) override;
    virtual void EvaluateSkeletalControl_AnyThread(FComponentSpacePoseContext& Output, TArray<FBoneTransform>& OutBoneTransforms) override;

private:
    // Written in game-thread PreUpdate, read during animation update.
    float CachedMoveSpeed = 0.f;
    float ReportedMoveSpeed = 0.f;
    float MeasuredMoveSpeed = 0.f;
    FVector PreviousOwnerPosition = FVector::ZeroVector;
    bool bHasPreviousOwnerPosition = false;
    bool bUsingMeasuredSpeed = false;
    double DebugRequestedTravel = 0.0;
    double DebugAppliedTravel = 0.0;
    double DebugLiftHeight = 0.0;
    double DebugIKError = 0.0;
    float EffectiveMoveSpeed = 0.f;
    double WalkPhase = 0.0; // cycles, wrapped to [0, 1)
    double GaitClock = 0.0; // continuous gait cycles for smooth deterministic timing variation
    double DebugSupportDrive = 0.0;
    double DebugFootReachCorrection = 0.0; // maximum endpoint projection this evaluation
    double WalkWeight = 0.0;
    double SmoothedSpeedRatio = 0.0;
    double EffectiveWalkFrequency = 0.0;
    struct FGroundSample
    {
        bool bHit = false;
        FVector Point = FVector::ZeroVector;
        FVector Normal = FVector::UpVector;
        FVector Request = FVector::ZeroVector;
        double MissTime = 0.0;
        double PendingTime = 0.0;
        double PendingZ = 0.0;
    };
    TArray<FCompactPoseBoneIndex> TerrainBones;
    TArray<FVector> SpineRequests, FootRequests, FootDebugTargets, FootDebugActual;
    TArray<FGroundSample> SpineGround, FootGround;
    TArray<double> HeightOffsets, FootHeights;
    TArray<uint8> SpineHeightValid;
    int32 NegativeScaleBones = 0;
    int32 ScaleHandednessMismatch = 0;
    int32 ValidSpineHits = 0;
    int32 ValidFootHits = 0;
    int32 DebugGroundIKFeet = 0;
    double DebugGroundIKAlpha = 0.0;
    TArray<uint8> FootHeightValid;
    double TerrainDt = 0.0;
    double TraceElapsed = 1.0;
    // Evaluation publishes input guide positions in component space.
    // Only PreUpdate traces; no world access in the worker-thread solver.
    TArray<FVector> SurfaceGuideCS;
    TArray<FKMSegmentSurfaceProbe> SurfaceProbes;
    TArray<FVector> SurfaceDebugPath;
    double SurfaceTraceElapsed = 1.0;
    bool bIsSurfacePathApplied = false;
    bool bWasSurfaceBodyOnly = false;
    double DebugSurfaceLinkError = 0.0;
    double DebugSurfaceHeadLift = 0.0;
    int32 DebugSurfaceHits = 0;
    void ResetSurfaceTraversal();
    void UpdateSurfaceProfile(const USkeletalMeshComponent* mesh, double deltaTime);
    struct FFootPlantState
    {
        bool bValid = false; // swing trajectory initialized
        bool bSwing = false;
        bool bGroundReachable = false;
        bool bIsAnchorLocked = false; // independent of gait frequency
        double AnchorMissTime = 0.0;
        // Release the old endpoint smoothly into the existing nominal swing.
        bool bIsLockReleaseActive = false;
        double LockReleaseElapsed = 0.0;
        double LockReleaseDuration = 0.1;
        FVector LockReleaseOffsetWorld = FVector::ZeroVector;
        bool bIsLanding = false;
        bool bNeedsReplant = false;
        bool bHasActualFoot = false;
        double LandingElapsed = 0.0;
        double LandingDuration = 0.0;
        FVector LandingStartWorld = FVector::ZeroVector;
        FVector LandingEndWorld = FVector::ZeroVector;
        FVector LastActualFootWorld = FVector::ZeroVector;
        // Two consecutive solved endpoints allow relative approach detection.
        bool bHasEncounterSample = false;
        bool bHasPreviousActualFoot = false;
        FVector PreviousActualFootWorld = FVector::ZeroVector;
        // Predicted world-space landing. Update only early in swing;
        // hold XY fixed for the approach and subsequent touchdown.
        bool bHasSwingPlan = false;
        bool bHasSwingGround = false;
        uint32 SwingPlanSerial = 0;
        double SwingGroundMissTime = 0.0;
        FVector SwingPlanWorld = FVector::ZeroVector;
        double SwingGroundZ = 0.0;
        // Actual per-leg support duration and hip motion from the preceding
        // evaluation. Previous raw hip excludes body-reaction bob/roll.
        double StanceElapsed = 0.0;
        double LastPhysicalReach = 0.0;
        bool bHasPreviousHip = false;
        FVector PreviousHipWorld = FVector::ZeroVector;
        FVector PreviousHipReaction = FVector::ZeroVector;
        // A local phase override advances this leg only and rejoins the
        // shared wave in stance, never by restarting an active swing.
        bool bAdaptiveCycle = false;
        bool bIsClusterHolding = false;
        // V3.30: hold a selected stance pose in body space, not a world anchor.
        bool bIsParticipationResting = false;
        bool bIsParticipationWaking = false;
        bool bIsRestHandoffWake = false;
        bool bParticipationWakePending = false;
        bool bParticipationStartValid = false;
        double ParticipationAge = 0.0;
        double ParticipationHipGapWorld = 0.0;
        FVector ParticipationStartBodyLocal = FVector::ZeroVector;
        // Reversible pose offset; never modify the original captured stance.
        FVector RestClusterOffsetBodyLocal = FVector::ZeroVector;
        // V3.35: only consecutive solved samples from the same rest episode.
        bool bHasRestSlipSample = false;
        double RestSlipDistanceWorld = 0.0;
        double RestSlipReferenceGapWorld = 0.0;
        FVector RestSlipPreviousFootWorld = FVector::ZeroVector;
        FVector RestSlipPreviousClusterOffsetBodyLocal = FVector::ZeroVector;
        void ResetRestSlip()
        {
            bHasRestSlipSample = false;
            RestSlipDistanceWorld = 0.0;
            RestSlipReferenceGapWorld = 0.0;
            RestSlipPreviousFootWorld = FVector::ZeroVector;
            RestSlipPreviousClusterOffsetBodyLocal = FVector::ZeroVector;
        }
        void UpdateRestSlipSample(const FVector& actualFootWorld,
            const FVector& clusterDeltaWorld, bool bCanSample, double maxSampleDistance)
        {
            if (bCanSample == false || ParticipationHipGapWorld <= UE_SMALL_NUMBER)
            {
                // Missing support/solve breaks sample continuity, not the
                // already measured distance during this rest episode.
                bHasRestSlipSample = false;
                return;
            }
            if (RestSlipReferenceGapWorld <= UE_SMALL_NUMBER)
            {
                // Fixed per episode: a compressed inner turn must not
                // suddenly shrink an existing distance budget.
                RestSlipReferenceGapWorld = ParticipationHipGapWorld;
            }
            if (bHasRestSlipSample == true)
            {
                FVector delta = actualFootWorld - RestSlipPreviousFootWorld;
                delta.Z = 0.0;
                const double rawDistance = delta.Size();
                if (rawDistance > maxSampleDistance)
                {
                    // A discontinuity is not a continuous sliding contact.
                    RestSlipDistanceWorld = 0.0;
                    RestSlipReferenceGapWorld = ParticipationHipGapWorld;
                }
                else
                {
                    FVector clusterDelta = clusterDeltaWorld;
                    clusterDelta.Z = 0.0;
                    const double clusterDistance = clusterDelta.Size();
                    if (clusterDistance > UE_SMALL_NUMBER)
                    {
                        // Discount only the measured component in the
                        // intended clustering direction, never more than
                        // the authored offset change. Segment transport
                        // and all other actual XY motion still count.
                        const FVector direction = clusterDelta / clusterDistance;
                        delta -= direction * FMath::Clamp(FVector::DotProduct(delta, direction), 0.0, clusterDistance);
                    }
                    RestSlipDistanceWorld += delta.Size();
                }
            }
            RestSlipPreviousFootWorld = actualFootWorld;
            RestSlipPreviousClusterOffsetBodyLocal = RestClusterOffsetBodyLocal;
            bHasRestSlipSample = true;
        }
        double GetRestSlipRatio() const
        {
            return RestSlipReferenceGapWorld > UE_SMALL_NUMBER
                ? RestSlipDistanceWorld / RestSlipReferenceGapWorld : 0.0;
        }
        // A release episode survives changes in neighboring pose membership.
        // Unscheduled legs have ID 0. Never restart its timer every frame.
        uint64 RestClusterReleaseGroupId = 0;
        double RestClusterReleaseDelay = 0.0;
        bool bIsRestClusterReleaseStarted = false;
        // Separate signed countdown for the visual offset. Negative means
        // elapsed release time. Keep the episode until this rest pose ends.
        double RestClusterPoseReleaseRemaining = 0.0;
        bool bIsRestClusterPoseReleaseStarted = false;
        FVector RestClusterPoseReleaseStartOffsetBodyLocal = FVector::ZeroVector;
        void ResetRestClusterRelease()
        {
            RestClusterReleaseGroupId = 0;
            RestClusterReleaseDelay = 0.0;
            bIsRestClusterReleaseStarted = false;
            RestClusterPoseReleaseRemaining = 0.0;
            bIsRestClusterPoseReleaseStarted = false;
            RestClusterPoseReleaseStartOffsetBodyLocal = FVector::ZeroVector;
        }
        double ParticipationHoldSweep = 0.0;
        double ParticipationHoldPush = 0.0;
        double ParticipationWakeDuration = 0.15;
        bool bParticipationWasNominalSwing = false;
        bool bParticipationHasNominalPhase = false;
        uint32 AdaptiveSerial = 0;
        double AdaptivePhase = 0.0;
        double AdaptiveSwing = 0.5;
        double AdaptiveRate = 1.0;
        double AdaptiveSwingRate = 1.0;
        double RearLagRatio = 0.0;
        FVector RecoveryTravelDirectionCS = FVector::ZeroVector;
        double RecoveryLocalSpeed = 0.0;
        bool bCatchUpCycleValid = false;
        uint32 CatchUpSerial = 0;
        double SwingCatchUpFactor = 1.0;
        double SwingForwardProgress = 0.0;
        double AdaptiveStanceAge = 0.0;
        double AdaptivePreviousStride = 1.0;
        double AdaptiveStartSweep = -1.0;
        double AdaptiveStartPush = 1.0;

        void BeginLanding(const FVector& start, const FVector& end, double duration)
        {
            LandingStartWorld = start;
            LandingEndWorld = end;
            LandingElapsed = 0.0;
            LandingDuration = duration;
            bIsLanding = true;
            AnchorMissTime = 0.0;
        }

        FVector AdvanceLanding(double deltaTime)
        {
            LandingElapsed = FMath::Min(LandingDuration, LandingElapsed + FMath::Max(0.0, deltaTime));
            const double t = LandingDuration > UE_SMALL_NUMBER
                ? FMath::Clamp(LandingElapsed / LandingDuration, 0.0, 1.0) : 1.0;
            return FMath::Lerp(LandingStartWorld, LandingEndWorld, t*t*(3.0 - 2.0*t));
        }

        bool IsLandingComplete() const
        {
            return LandingElapsed >= LandingDuration;
        }
        double GroundIKAlpha = 0.0;
        // Store the last unblended correction in body-local orientation,
        // not an airborne world-space foot lock.
        FVector GroundCorrectionBodyLocal = FVector::ZeroVector;
        FVector Anchor = FVector::ZeroVector;
        FVector SwingStart = FVector::ZeroVector;
        FVector LastTarget = FVector::ZeroVector;
    };
    TArray<FFootPlantState> FootPlants;
    double ParticipationLowSupportTime = 0.0;
    int32 DebugParticipationActive = 0;
    int32 DebugParticipationResting = 0;
    int32 DebugParticipationWaking = 0;
    int32 DebugParticipationTarget = 0;
    int32 DebugRestClusterPairs = 0;
    int32 DebugRestClusterTriples = 0;
    uint64 NextRestClusterReleaseGroupId = 1;
    int32 DebugRestClusterReleasePending = 0;
    int32 DebugRestClusterReleased = 0;
    int32 DebugRestClusterPoseHolding = 0;
    int32 DebugRestClusterPoseReleasing = 0;
    int32 DebugRestClusterPoseReleased = 0;
    int32 DebugRestEncounterWakes = 0;
    int32 DebugRestTimeoutWakes = 0;
    int32 DebugRestHandoffDeferred = 0;
    int32 DebugRestSlipWakes = 0;
    double DebugRestSlipMaxRatio = 0.0;
    void UpdateLegParticipation();
    bool IsDynamicParticipationEnabled() const;
    bool IsRestClusterTimedReleaseEnabled() const;
    bool IsRestHandoffEnabled() const;
    int32 DebugFootprintGroups = 0;
    int32 DebugGroupWaiting = 0;
    int32 DebugGroupHandoffs = 0;
    struct FFootprint
    {
        FVector Point = FVector::ZeroVector; // world-space ground target including offset
        double Time = 0.0;
        uint64 Id = 0;
        uint64 ClusterId = 0;
        int32 OriginPair = INDEX_NONE;
        int32 ClusterSize = 2;
        FVector ClusterCenter = FVector::ZeroVector;
        FVector ClusterForward = FVector::ZeroVector;
        double ClusterTime = 0.0;
    };
    struct FFootprintTrack
    {
        TArray<FFootprint, TInlineAllocator<8>> Released;
        FFootprint Contact;
        FFootprint Plan;
        uint32 Cycle = 0;
        uint64 LastUsedSource = 0;
        uint64 LastUsedCluster = 0;
        bool bIsCycleValid = false;
        bool bHasContact = false;
        bool bHasPlan = false;
        bool bIsPlanAccepted = false;
        bool bIsPlanRejected = false;
        double PlanAlpha = 0.0;
    };
    // One bounded release gate per confirmed world-space footprint cluster.
    struct FClusterReleaseState
    {
        double FirstRequestTime = -1.0;
        double ReleaseTime = -1.0;
        double LastReleaseTime = -1.0;
        double LastSeenTime = 0.0;
    };
    TMap<uint64, FClusterReleaseState> ClusterReleases;
    int32 DebugClusterWaiting = 0;
    int32 DebugClusterReleased = 0;
    int32 DebugClusterEmergency = 0;
    TArray<FFootprintTrack> FootprintTracks;
    TArray<FGroundSample> FootprintGround;
    double FootprintTime = 0.0;
    uint64 NextFootprintId = 1;
    FVector PreviousFootprintMeshPosition = FVector::ZeroVector;
    bool bIsFootprintMeshPositionValid = false;
    int32 DebugSharedPlans = 0;
    int32 DebugSharedLandings = 0;
    int32 DebugMaxClusterSpan = 0;
    int32 DebugFootprintContacts = 0;
    int32 DebugFootprintHistory = 0;
    double DebugSharedLandingError = 0.0;
    void ResetFootprints();
    bool IsSharedFootprintsEnabled() const;
    void PrepareFootprintCycles(const FTransform& meshWorld);
    bool IsClusterLandingClear(int32 index, const FFootprint& plan, double minDistance, bool bCheckReservations) const;
    bool FindSharedFootprint(int32 index, const FTransform& meshWorld, const FVector& predictedHip,
        const FVector& predictedLanding, const FVector& forward, const FVector& lateral, double restWidth,
        double reach, double secondsUntilLanding, FFootprint& result) const;
    enum class EStepStage : uint8 { Release, Fold, Reach, Plant, Load, Push };
    struct FOrganicStep
    {
        double Phase = 0.0;
        double Swing = 0.5;
        double Rate = 1.0; // sampled local cycles per master cycle
        double PhaseBias = 0.0; // preferred offset, not a forced phase
        double HoverFraction = 0.0; // proportion of swing spent near the apex
        double ReleaseHold = 0.0; // bounded wait for nearby stance support
        double Stride = 1.0;
        // Last completed cycle's stride: preserves the swing start endpoint.
        double PreviousStride = 1.0;
        double Height = 1.0;
        double Inward = 0.12;
        double Bend = 1.0;
        uint32 Serial = 0;
        EStepStage Stage = EStepStage::Load;
    };
    TArray<FOrganicStep> OrganicSteps;
    // Per-evaluation effective steps; OrganicSteps and GaitClock are untouched.
    TArray<FOrganicStep> RuntimeSteps;
    void UpdateAdaptiveSteps(const FTransform& meshWorld);
    EKMSegmentLegPreset OrganicPreset = EKMSegmentLegPreset::Balanced;
    bool bOrganicPreview = false;
    bool bOrganicFrozen = false;
    bool bIsOrganicIndependent = false;
    bool bIsOrganicCoordinated = false;
    bool IsHeavyCoordinatedTiming() const;
    double GetHeavyStanceGoal() const;
    void UpdateHeavyCoordinatedStep(FOrganicStep& step, int32 index, bool bResample) const;
    bool IsHeavyIndependentTiming() const;
    void SampleHeavyTiming(FOrganicStep& step, int32 index) const;
    void AdvanceHeavyTiming(double advance);
    void UpdateOrganicSteps(double advance, bool bFreeze);
    void SampleOrganicStep(FOrganicStep& Step, int32 Index) const;
    struct FBodyReaction
    {
        // Local channels: vertical bob (cm), axial roll (degrees).
        double Value[2] = {};
        double Velocity[2] = {};
    };
    TArray<FBodyReaction> BodyReactions;
    double DebugDesiredBob = 0.0;
    double DebugDesiredRoll = 0.0;
    double DebugBodyBob = 0.0;
    double DebugBodyRoll = 0.0;
    double DebugFootHeightDifference = 0.0;
    int32 DebugPlantedFeet = 0;
    int32 DebugAdaptiveReleased = 0;
    int32 DebugAdaptiveEmergency = 0;
    int32 DebugAdaptiveDeferred = 0;
    int32 DebugAdaptiveActive = 0;
    double DebugMaxStanceReach = 0.0;
    double DebugMaxRearLag = 0.0;
    int32 DebugRearReleased = 0;
    int32 DebugCatchUpSwings = 0;
    int32 DebugFootLockReleased = 0;
    double DebugFootLockError = 0.0;
    int32 DebugSeparatedPairs = 0;
    double DebugRemainingOverlap = 0.0;
    EKMSegmentLegPreset PreviousGaitPreset = EKMSegmentLegPreset::Balanced;
    bool bPreviousTestWalking = false;
    TArray<FKMSegmentLegRuntime> Legs;
    TArray<FVector> HipPositions;
    TArray<FVector> BodyPositions;
    FKMSegmentLegSettings ResolvedSettings;
    void ResolveSettings();
    bool HasGround(const TArray<FGroundSample>& Samples, int32 Index, const FVector& Request) const;
    void SolveBody(FComponentSpacePoseContext& Output, const FTransform& MeshWorld, TArray<FTransform>& OriginalBody, TArray<FTransform>& AdjustedBody, TArray<FBoneTransform>& OutBoneTransforms);
    void SolveLegs(FComponentSpacePoseContext& Output, const FTransform& MeshWorld, const TArray<FTransform>& OriginalBody, const TArray<FTransform>& AdjustedBody, TArray<FBoneTransform>& OutBoneTransforms);
    void SolveLegIK(TArray<FTransform, TInlineAllocator<8>>& Solved, FVector& Tip, const FVector& Target,
        const FVector& Forward, double JointCorridor) const;
    void SolveLockedLegIK(TArray<FTransform, TInlineAllocator<8>>& solved, FVector& tip, const FVector& target) const;
    static FKMSegmentLegSettings MakePreset(EKMSegmentLegPreset InPreset);
    FTransform ReferenceComponentTransform(FCompactPoseBoneIndex Index, const FBoneContainer& RequiredBones) const;
    bool BuildLeg(int32 PairIndex, bool bLeft, const FBoneContainer& RequiredBones, FKMSegmentLegRuntime& Leg) const;
};
