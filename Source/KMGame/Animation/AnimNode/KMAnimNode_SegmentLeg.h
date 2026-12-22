#pragma once

#include "CoreMinimal.h"
#include "Engine/EngineTypes.h"
#include "BoneControllers/AnimNode_SkeletalControlBase.h"
#include "KMAnimNode_SegmentLeg.generated.h"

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
    UPROPERTY(EditAnywhere, Category="Body", meta=(ClampMin="0"))
    float GroundHeightSmoothTime = 0.15f;
    UPROPERTY(EditAnywhere, Category="Body", meta=(ClampMin="0", ClampMax="85"))
    float MaxSpinePitch = 20.f;
    UPROPERTY(EditAnywhere, Category="Body", meta=(ClampMin="0", ClampMax="85"))
    float MaxSpinePitchChange = 12.f;
    UPROPERTY(EditAnywhere, Category="Body", meta=(ClampMin="0"))
    float MaxHeightAdjustment = 100.f;
    UPROPERTY(EditAnywhere, Category="Body", meta=(ClampMin="0", ClampMax="1"))
    float SpineHeightSmoothing = 0.8f;
    UPROPERTY(EditAnywhere, Category="Body", meta=(ClampMin="0", ClampMax="2"))
    float BodyDynamicsStrength = 1.f;
    // Maximum support-driven vertical offset, in component-space cm.
    UPROPERTY(EditAnywhere, Category="Body", meta=(ClampMin="0", ClampMax="100"))
    float BobAmplitude = 15.f;
    UPROPERTY(EditAnywhere, Category="Body", meta=(ClampMin="0.04", ClampMax="1"))
    float BobResponseTime = 0.16f;
    UPROPERTY(EditAnywhere, Category="Body", meta=(ClampMin="0", ClampMax="35"))
    float MaxRollAngle = 9.f;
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
    // Deterministic test gait: exact half-cycle side offset, equal swing/stance,
    // generic organic variation disabled. Heavy independent timing overrides this lock.
    UPROPERTY(EditAnywhere, Category="Walking")
    bool StrictAlternatingGait = true;
    // Heavy only: independent shape variety, even with strict phase locking.
    // 0 = uniform V3.11 style, 1 = authored Heavy stride/lift/bend ranges.
    UPROPERTY(EditAnywhere, Category="Walking", meta=(ClampMin="0.0", ClampMax="1.0"))
    float HeavyStepVariationStrength = 1.f;
    // Heavy only. OFF restores the V3.12 master-clock gait.
    UPROPERTY(EditAnywhere, Category="Walking")
    bool HeavyIndependentTiming = true;
    // 0 = V3.12 timing; 1 = independent per-step duration, duty factor and hover.
    UPROPERTY(EditAnywhere, Category="Walking", meta=(ClampMin="0.0", ClampMax="1.0", EditCondition="HeavyIndependentTiming"))
    float HeavyTimingVariation = 1.f;
    // Soft phase attraction, never a phase reset. 0 = free-running local clocks.
    UPROPERTY(EditAnywhere, Category="Walking", meta=(ClampMin="0.0", ClampMax="1.0", EditCondition="HeavyIndependentTiming"))
    float HeavyPhaseCoupling = 0.25f;
    UPROPERTY(EditAnywhere, Category="Walking", meta=(ClampMin="0"))
    float StrideLength = 65.f;
    UPROPERTY(EditAnywhere, Category="Walking", meta=(ClampMin="0"))
    float StepHeight = 18.f;
    UPROPERTY(EditAnywhere, Category="Walking", meta=(ClampMin="0.1", ClampMax="0.95", EditCondition="!StrictAlternatingGait"))
    float StanceRatio = 0.5f;
    UPROPERTY(EditAnywhere, Category="Walking", meta=(ClampMin="0.1", ClampMax="6.0"))
    float BodyWaveCycles = 1.5f;
    UPROPERTY(EditAnywhere, Category="Walking", meta=(EditCondition="!StrictAlternatingGait"))
    float LeftRightPhaseOffset = 180.f;
    UPROPERTY(EditAnywhere, Category="Walking")
    bool WaveHeadToTail = true;
    UPROPERTY(EditAnywhere, Category="Walking", meta=(ClampMin="0", ClampMax="1"))
    float OrganicStrength = 0.15f;
    UPROPERTY(EditAnywhere, Category="Foot IK")
    bool EnableFootGroundIK = true;
    // Per-leg transition from FK to reachable ground IK, in seconds.
    UPROPERTY(EditAnywhere, Category="Foot IK", meta=(ClampMin="0", ClampMax="1"))
    float GroundIKBlendTime = 0.15f;
    UPROPERTY(EditAnywhere, Category="Foot IK")
    float FootGroundOffset = 2.f;
    UPROPERTY(EditAnywhere, Category="Foot IK", meta=(ClampMin="0"))
    float FootClearance = 5.f;
    UPROPERTY(EditAnywhere, Category="Foot IK", meta=(ClampMin="0", ClampMax="1"))
    float SeparationStrength = 1.f;
    UPROPERTY(EditAnywhere, Category="Foot IK", meta=(ClampMin="0.1", ClampMax="2"))
    float TipLengthRatio = 1.f;
    UPROPERTY(EditAnywhere, Category="Foot IK", meta=(ClampMin="1", ClampMax="16"))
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
    struct FFootPlantState
    {
        bool bValid = false;
        bool bSwing = false;
        bool bGroundReachable = false;
        double GroundIKAlpha = 0.0;
        // Store the last unblended correction in body-local orientation,
        // not an airborne world-space foot lock.
        FVector GroundCorrectionBodyLocal = FVector::ZeroVector;
        FVector Anchor = FVector::ZeroVector;
        FVector SwingStart = FVector::ZeroVector;
        FVector LastTarget = FVector::ZeroVector;
    };
    TArray<FFootPlantState> FootPlants;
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
    EKMSegmentLegPreset OrganicPreset = EKMSegmentLegPreset::Balanced;
    bool bOrganicPreview = false;
    bool bOrganicFrozen = false;
    bool bIsOrganicIndependent = false;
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
    static FKMSegmentLegSettings MakePreset(EKMSegmentLegPreset InPreset);
    FTransform ReferenceComponentTransform(FCompactPoseBoneIndex Index, const FBoneContainer& RequiredBones) const;
    bool BuildLeg(int32 PairIndex, bool bLeft, const FBoneContainer& RequiredBones, FKMSegmentLegRuntime& Leg) const;
};
