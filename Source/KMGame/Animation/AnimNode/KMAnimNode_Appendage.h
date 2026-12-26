#pragma once

#include "CoreMinimal.h"
#include "BoneControllers/AnimNode_SkeletalControlBase.h"
#include "KMAnimNode_Appendage.generated.h"

class USkeletalMeshComponent;

UENUM(BlueprintType)
enum class EKMAppendageMode : uint8
{
    Procedural,
    Target,
    Animation
};

UENUM(BlueprintType)
enum class EKMAppendageMotionState : uint8
{
    Relax,
    Run,
    Berserker
};

USTRUCT(BlueprintType)
struct FKMAppendageChain
{
    GENERATED_BODY()

    UPROPERTY(EditAnywhere, Category = "Chain")
    FBoneReference StartBone;

    UPROPERTY(EditAnywhere, Category = "Chain")
    FBoneReference EndBone;
};

// World-space sphere-center contact plane, sampled on the game thread.
struct FKMAppendageContactState
{
    FVector PointWorld = FVector::ZeroVector;
    FVector NormalWorld = FVector::ZeroVector;
    double Weight = 0.0;
    double MissSeconds = 0.0;
    bool bIsActive = false;
    bool bIsDynamic = false;
    bool bIsInitialOverlap = false;
    bool bIsSupport = false;
    uint32 ColliderId = 0;
};

// Free motion is independent of collision. Never feed the contact-corrected
// direction back into the free motion filter.
struct FKMAppendageLinkState
{
    FVector DirectionWorld = FVector::ZeroVector;
    // Independent head attitude and local animation histories.
    FQuat ExplorationHeadWorld = FQuat::Identity;
    FVector ExplorationLocalDirection = FVector::ZeroVector;
    bool bHasExplorationHistory = false;
    double ExplorationRollDegrees = 0.0;
    FKMAppendageContactState VisibleContact;
    FKMAppendageContactState DesiredContact;
    FKMAppendageContactState MotionContact;
    FKMAppendageContactState SupportContact;
    FVector PreviousSupportNormal = FVector::ZeroVector;
    double PreviousNormalStep = 0.0;
};

// Temporary contact plane in component space, used only by the solver.
struct FKMAppendageContactPlane
{
    FVector Point = FVector::ZeroVector;
    FVector Normal = FVector::ZeroVector;
    double Weight = 0.0;
    double PatchRadiusSquared = 0.0;
    double Strength = 0.0;
    bool bIsHard = false;
    // World-space provenance for same-collider side locks. Safe on workers.
    FVector PointWorld = FVector::ZeroVector;
    FVector NormalWorld = FVector::ZeroVector;
    double PatchRadiusWorld = 0.0;
    double AgeSeconds = 0.0;
    uint32 ColliderId = 0;
    bool bIsInitialOverlap = false;
    bool bIsDynamic = false;
    bool bIsSideCorrected = false;
    bool bIsSupport = false;
    double SupportGap = 0.0;
    int32 LinkIndex = INDEX_NONE;
};

// Trace is sampled only when explicitly enabled. Angles are degrees;
// positions are component space unless a field explicitly says World.
enum class EKMAppendageTraceStage : uint8
{
    CachedVisible,
    CachedDesired,
    CachedMotion,
    CachedPrediction,
    CachedSurface,
    PersistentSupport,
    SeedDesired,
    SeedResolve,
    SeedMotion,
    SolverRecheck,
    FinalResolve,
    FinalMotion,
    CurvatureRecheck,
    Readback,
    ReadbackComplex,
    RelaxGround,
    Count
};

struct FKMAppendageTraceSweep
{
    int32 Tests = 0;
    int32 Hits = 0;
    int32 InitialOverlaps = 0;
    bool bIsLastHit = false;

    FVector LastStartWorld = FVector::ZeroVector;
    FVector LastEndWorld = FVector::ZeroVector;

    FVector HitStartWorld = FVector::ZeroVector;
    FVector HitEndWorld = FVector::ZeroVector;
    FVector HitLocationWorld = FVector::ZeroVector;
    FVector ImpactPointWorld = FVector::ZeroVector;
    FVector NormalWorld = FVector::ZeroVector;
    FVector ImpactNormalWorld = FVector::ZeroVector;
    double HitTime = 0.0;
    double PenetrationDepth = 0.0;
    int32 ObjectType = INDEX_NONE;
    bool bIsHitInitialOverlap = false;
    FString Collider;
};

struct FKMAppendageTraceLink
{
    FKMAppendageTraceSweep Sweeps[static_cast<int32>(EKMAppendageTraceStage::Count)];
    double PreviousDirectionDeltaDegrees = -1.0;
    double NormalStep = 0.0;
    double RootNormalStep = 0.0;
    double InputNormalStep = 0.0;
    double FreeNormalStep = 0.0;
    double SolverNormalStep = 0.0;
    double RelativeNormalStep = 0.0;
    bool bIsMotionHistoryValid = false;
    bool bIsTransitionDamped = false;
    int32 TransitionSourceLink = INDEX_NONE;
    double TransitionStepBefore = 0.0;
    double TransitionStepAfter = 0.0;
    bool bIsSupported = false;
    bool bIsNormalReversal = false;
    int32 NormalSourceLink = INDEX_NONE;
};

struct FKMAppendageChainTrace
{
    bool bIsSampling = false;
    bool bIsPending = false;
    bool bIsDirect = false;
    bool bIsEventDriven = false;
    bool bIsPeriodic = true;
    bool bIsTraceComplex = false;
    bool bIsWorldDynamicCollisionEnabled = false;
    int32 HardPlanes = 0;
    int32 MergedPlanes = 0;
    int32 SuppressedPlanes = 0;
    int32 InfeasibleLinks = 0;
    int32 SideCorrectedPlanes = 0;
    int32 SideLockCount = 0;
    int32 LookAheadCaps = 0;
    int32 CurvatureAttempts = 0;
    int32 CurvatureAccepted = 0;
    int32 CurvatureRejected = 0;
    int32 CurvatureSceneRejected = 0;
    double CurvatureBeforeDegrees = 0.0;
    double CurvatureAfterDegrees = 0.0;
    int32 PlaneViolationLinks = 0;
    int32 SurfaceProbes = 0;
    int32 SurfaceHits = 0;
    int32 SupportProbes = 0;
    int32 SupportHits = 0;
    int32 SupportedLinks = 0;
    int32 DampedLinks = 0;
    int32 TransitionDampedLinks = 0;
    double MaxTransitionReduction = 0.0;
    double MaxRootNormalStep = 0.0;
    double MaxInputNormalStep = 0.0;
    double MaxFreeNormalStep = 0.0;
    double MaxSolverNormalStep = 0.0;
    bool bIsWideExploration = false;
    int32 MotionState = INDEX_NONE;
    double MotionRangeScale = 1.5;
    double MotionSpeedScale = 1.0;
    double WavePhase = 0.0;
    double SweepPhase = 0.0;
    double MaxAppliedRollDegrees = 0.0;
    int32 RelaxProbePhase = INDEX_NONE;
    double RelaxProbeProgress = 0.0;
    bool bIsRelaxTipContact = false;
    FVector RelaxProbeTarget = FVector::ZeroVector;
    double RelaxProbeFreeError = 0.0;
    double RelaxProbeFinalError = 0.0;
    bool bIsRelaxGroundFound = false;
    bool bIsRelaxGroundGuided = false;
    double RelaxGroundGap = 0.0;
    double RelaxRootPitch = 0.0;
    double RelaxTipPitch = 0.0;
    double RelaxTipHeight = 0.0;
    FVector RelaxUpWorld = FVector::ZeroVector;
    FVector RelaxForwardWorld = FVector::ZeroVector;
    int32 RelaxFrameSource = INDEX_NONE;
    double RequestedTipYaw = 0.0;
    double FreeTipYaw = 0.0;
    double FinalTipYaw = 0.0;
    double RootFollowLag = 0.0;
    double TipFollowLag = 0.0;
    double ShapeWeight = 1.0;
    double RootWorldSpeed = 0.0;
    double TravelRate = 1.0;
    double MotionClockRate = 0.0;
    double FreeSagittalAngle = 0.0;
    double FinalSagittalAngle = 0.0;
    double FreeLateralRatio = 0.0;
    double TipRelativeSpeed = 0.0;
    double FreeTotalBend = 0.0;
    double FinalTotalBend = 0.0;
    double FreeRootMidAngle = 0.0;
    double FreeMidTipAngle = 0.0;
    FVector ExplorationForward = FVector::ZeroVector;
    FVector ExplorationOutward = FVector::ZeroVector;
    FVector ExplorationUp = FVector::ZeroVector;
    int32 NormalReversals = 0;
    double MaxNormalStep = 0.0;
    double MaxPlaneViolation = 0.0;
    double CacheLeadDistance = 0.0;
    bool bIsPassThrough = false;
    uint64 Frame = 0;
    uint64 Sample = 0;
    uint32 BoneRevisionBefore = 0;
    int32 SolverPasses = 0;
    int32 EvaluationCount = 0;
    int32 Mode = 0;
    double DeltaSeconds = 0.0;
    double Alpha = 0.0;
    double ActualAlpha = 0.0;
    double Radius = 0.0;
    FTransform MeshWorld = FTransform::Identity;
    TArray<FKMAppendageTraceLink> Links;
    TArray<FVector> PreviousPositions;
    TArray<FVector> SeedPositions;
    TArray<FVector> RelaxedPositions;
    TArray<FVector> SolverPositions;
    TArray<FQuat> OutputRotations;
};

// Shared exploration timing or per-chain attachment/contact state.
// Smoothed range and playback speed control the shared probe motion.
struct FKMAppendageExplorationState
{
    bool bIsInitialized = false;
    double MotionRangeScale = 1.5;
    double MotionSpeedScale = 1.0;
    double ShapePhase = 0.0;
    double SweepPhase = 0.0;
    double ContactAnimationWeight = 0.0;
    double ChainLengthWorld = 0.0;
    double RootWorldSpeed = 0.0;
    double TravelRate = 1.0;
    double MotionClockRate = 0.0;
};

enum class EKMAppendageRelaxProbePhase : uint8
{
    Reach,
    Probe,
    Sweep,
    Lift
};

// Worker-safe per-antenna exploration. Targets are in anatomical frame,
// normalized to the component-space chain length. Only the contact plane is world space.
struct FKMAppendageRelaxProbeState
{
    EKMAppendageRelaxProbePhase Phase = EKMAppendageRelaxProbePhase::Reach;
    double PhaseSeconds = 0.0;
    double PhaseDuration = 0.0;
    uint32 Cycle = 0;
    bool bIsInitialized = false;
    bool bIsSweepOutward = true;
    bool bHasTipContact = false;
    // Keep the V1.23 reference targets and their interpolated inner boundary.
    // Apply the live motion range only when using the target for animation/query.
    double StartNearSide = 0.20;
    double EndNearSide = 0.20;
    double NearSide = 0.20;
    FVector StartTarget = FVector::ZeroVector;
    FVector EndTarget = FVector::ZeroVector;
    FVector Target = FVector::ZeroVector;
    FVector FilteredTarget = FVector::ZeroVector;
    FVector ContactPointWorld = FVector::ZeroVector;
    FVector ContactNormalWorld = FVector::ZeroVector;
};

// Previous evaluated anatomical frame for game-thread surface queries.
struct FKMAppendageRelaxGroundRequest
{
    bool bIsValid = false;
    uint32 Cycle = 0;
    double ChainLength = 0.0;
    FVector Anchor = FVector::ZeroVector;
    FVector Forward = FVector::ForwardVector;
    FVector Outward = FVector(0.0, 1.0, 0.0);
    FVector Up = FVector::UpVector;
    FVector Target = FVector::ZeroVector;
};

// A query suggestion, not a physical contact or solver constraint.
struct FKMAppendageRelaxGroundSample
{
    bool bIsValid = false;
    uint32 Cycle = 0;
    FVector PointWorld = FVector::ZeroVector;
    FVector NormalWorld = FVector::ZeroVector;
};

struct FKMAppendageChainState
{
    FCompactPoseBoneIndex HeadParentBone = FCompactPoseBoneIndex(INDEX_NONE);
    FVector RelaxReferenceForwardLocal = FVector::ForwardVector;
    FVector RelaxReferenceOutwardLocal = FVector::RightVector;
    FKMAppendageExplorationState Exploration;
    FKMAppendageRelaxProbeState RelaxProbe;
    FKMAppendageRelaxGroundRequest RelaxGroundRequest;
    FKMAppendageRelaxGroundSample RelaxGroundSample;
    TArray<FCompactPoseBoneIndex> Bones;
    TArray<int32> MeshBoneIndices;
    FKMAppendageChainTrace Trace;
    TArray<FKMAppendageLinkState> Links;
    TArray<FTransform> Input;
    TArray<FVector> Positions;
    TArray<FVector> DesiredPositions;
    TArray<double> Lengths;
    TArray<double> BendCosines;
    TArray<double> ContactInfluences;
    TArray<FKMAppendageContactPlane> ContactPlanes;
    // Last trusted static contact side, local to this chain; no UObject access in Evaluate.
    TArray<FKMAppendageContactPlane> SideLocks;
    FTransform PreviousMeshWorld = FTransform::Identity;

    // Completed evaluation's query endpoints, consumed only in PreUpdate.
    TArray<FVector> ProbeEnds;
    TArray<FVector> PreviousWorldPositions;
    // Independent incoming and procedural histories, not solver-corrected.
    TArray<FVector> PreviousInputWorldPositions;
    TArray<FVector> PreviousFreeWorldPositions;
    FVector PreviousRootWorldStep = FVector::ZeroVector;
    TArray<FVector> PreviousRootLocalDirections;
    TArray<FVector> SeedDirections;
    TArray<FVector> PreviousSurfacePoints;
    bool bIsPersistentContactEnabled = true;
    bool bIsCurvatureDistributionEnabled = true;
    bool bIsTransitionDampingEnabled = true;
    double ContactSupportDistance = 3.0;
    double ContactDampingResponse = 9.0;
    double ContactFrameSeconds = 1.0 / 60.0;
    // Diagnostic transition state; updated only when the game thread flushes.
    bool bIsPreviousTraceContact = false;
    bool bIsPreviousTraceSupport = false;
    uint32 LastTraceEvents = 0;
    TArray<double> PreviousContactInfluences;
    int32 UnresolvedLinks = 0;
    int32 InitialOverlapLinks = 0;
    double ControlWeight = 0.0;
    bool bHasPose = false;
};

USTRUCT(BlueprintInternalUseOnly)
struct KMGAME_API FKMAnimNode_Appendage : public FAnimNode_SkeletalControlBase
{
    GENERATED_BODY()

    FKMAnimNode_Appendage();

    UPROPERTY(EditAnywhere, Category = "Appendage")
    TArray<FKMAppendageChain> Chains;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Appendage", meta = (PinShownByDefault))
    EKMAppendageMode Mode = EKMAppendageMode::Procedural;

    // World-space aiming point. Target is visual aiming, not gameplay hit detection.
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Appendage", meta = (PinShownByDefault))
    FVector TargetWorldLocation = FVector::ZeroVector;

    // MotionState selects range (1.5 / 2.0 / 2.5) and speed (1.0 / 1.5 / 2.0).
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Procedural", meta = (PinShownByDefault))
    EKMAppendageMotionState MotionState = EKMAppendageMotionState::Relax;

    // All procedural states use the SegmentMover direction and surface normal.
    // Without a mover path, infer forward from the reference pose, or use the
    // manual forward axis when Auto Head Frame is disabled.
    UPROPERTY(EditAnywhere, Category = "Procedural|Frame")
    bool bIsAutoHeadFrameEnabled = true;

    UPROPERTY(EditAnywhere, Category = "Procedural|Frame", meta = (EditCondition = "!bIsAutoHeadFrameEnabled"))
    FVector HeadForwardAxis = FVector::ForwardVector;

    // Retained for existing AnimBlueprint data. Surface probing always uses
    // the mover normal (or world up in preview), not a guessed local up axis.
    UPROPERTY(EditAnywhere, Category = "Procedural|Frame")
    FVector HeadUpAxis = FVector::UpVector;

    // When evaluation actually runs on the game thread, query the current
    // incoming pose (after SpineFollow). Parallel evaluation uses cached queries.
    UPROPERTY(EditAnywhere, Category = "Collision")
    bool bIsSameFrameCollisionEnabled = true;

    UPROPERTY(EditAnywhere, Category = "Collision")
    bool bIsDrawCollisionDebug = false;

    UPROPERTY(EditAnywhere, Category = "Collision")
    bool bIsTraceComplex = false;

    // Environment only by default. WorldDynamic may include character attachments.
    // Pawn objects are never queried.
    UPROPERTY(EditAnywhere, Category = "Collision")
    bool bIsWorldDynamicCollisionEnabled = false;

    // Predict one component translation step and sweep endpoint motion in PreUpdate.
    UPROPERTY(EditAnywhere, Category = "Collision")
    bool bIsCachedMotionPredictionEnabled = true;

    // Revalidate near-surface contact without requiring visible penetration.
    UPROPERTY(EditAnywhere, Category = "Collision")
    bool bIsPersistentContactEnabled = true;

    // Spread a contact-induced sharp turn back into neighboring links.
    UPROPERTY(EditAnywhere, Category = "Collision")
    bool bIsCurvatureDistributionEnabled = true;

    // Damp normal motion in the free-to-contact transition, not tangential sliding.
    UPROPERTY(EditAnywhere, Category = "Collision")
    bool bIsTransitionDampingEnabled = true;

    // World centimeters. Contact can remain supported within this clearance.
    UPROPERTY(EditAnywhere, Category = "Collision", meta = (ClampMin = "0.1", ClampMax = "20.0"))
    float ContactSupportDistance = 3.0f;

    // Exponential response per second; smaller means stronger contact damping.
    UPROPERTY(EditAnywhere, Category = "Collision", meta = (ClampMin = "1.0", ClampMax = "60.0"))
    float ContactDampingResponse = 9.0f;

    // Same sphere radius for every link, in world centimeters.
    UPROPERTY(EditAnywhere, Category = "Collision", meta = (ClampMin = "0.1"))
    float CollisionRadius = 1.0f;

    // Diagnostic-only output. No changes to the collision/pose solver.
    UPROPERTY(EditAnywhere, Category = "Debug")
    bool bIsLoggingAppendageTrace = false;

    // Capture each frame when logging is enabled; dump abnormal events immediately.
    // Periodic samples remain available as a heartbeat.
    UPROPERTY(EditAnywhere, Category = "Debug")
    bool bIsEventTraceEnabled = true;

    // Periodic heartbeat interval in wall-clock seconds.
    UPROPERTY(EditAnywhere, Category = "Debug", meta = (ClampMin = "0.03", ClampMax = "2.0"))
    float AppendageTraceInterval = 0.20f;

    virtual void Initialize_AnyThread(const FAnimationInitializeContext& context) override;
    virtual void GatherDebugData(FNodeDebugData& debugData) override;
    virtual bool HasPreUpdate() const override;
    virtual void PreUpdate(const UAnimInstance* animInstance) override;

protected:
    virtual void InitializeBoneReferences(const FBoneContainer& requiredBones) override;
    virtual bool IsValidToEvaluate(const USkeleton* skeleton, const FBoneContainer& requiredBones) override;
    virtual void UpdateInternal(const FAnimationUpdateContext& context) override;
    virtual void EvaluateSkeletalControl_AnyThread(
        FComponentSpacePoseContext& output, TArray<FBoneTransform>& outBoneTransforms) override;

private:
    void InitializeRelaxReferenceFrames(const FBoneContainer& requiredBones);
    void EvaluateChain(FKMAppendageChainState& state, int32 chainIndex,
        FComponentSpacePoseContext& output, const FTransform& meshWorld,
        double deltaTime, const USkeletalMeshComponent* sameFrameMesh,
        TArray<FBoneTransform>& outBoneTransforms);

    TArray<FKMAppendageChainState> RuntimeChains;
    FKMAppendageExplorationState SharedExploration;
    TWeakObjectPtr<USkeletalMeshComponent> QueryMesh;
    // Sampled from the SegmentMover on the game thread, read only during evaluation.
    FVector RelaxHeadForwardWorld = FVector::ZeroVector;
    FVector RelaxSurfaceNormalWorld = FVector::UpVector;
    bool bHasRelaxMoverFrame = false;
    bool bIsUsingSameFrameCollision = false;
    double PendingDeltaTime = 0.0;
    double LastTraceTime = -1.0;
    uint64 TraceSample = 0;
};
