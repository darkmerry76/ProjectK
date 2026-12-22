#pragma once

#include "CoreMinimal.h"
#include "BoneControllers/AnimNode_SkeletalControlBase.h"
#include "KMAnimNode_SpineFollow.generated.h"

UENUM(BlueprintType)
enum class EKMSpineFollowRotationMode : uint8
{
    Free3D,
    FixedUp,
    SurfaceNormal
};

UENUM(BlueprintType)
enum class EKMSpineFollowSolverMode : uint8
{
    Legacy,
    PathHistory,
    ForwardPrediction,
    TargetIK,
    ReversePathHistory,
    ExternalPathHistory
};

USTRUCT(BlueprintType)
struct FKMSpineFollowChain
{
    GENERATED_BODY()

    UPROPERTY(EditAnywhere, Category = "Chain")
    FName ChainName;

    UPROPERTY(EditAnywhere, Category = "Chain")
    FBoneReference StartBone;

    UPROPERTY(EditAnywhere, Category = "Chain")
    FBoneReference EndBone;

    // Optional override. Otherwise use the node source, or StartBone.
    UPROPERTY(EditAnywhere, Category = "Path")
    FBoneReference PathSourceBone;

    UPROPERTY(EditAnywhere, Category = "Chain", meta = (ClampMin = "0.0", ClampMax = "1.0"))
    float Weight = 1.0f;

    // Signed distance in world centimeters. Positive = behind source.
    UPROPERTY(EditAnywhere, Category = "Path")
    float PathOffset = 0.0f;

    UPROPERTY(EditAnywhere, Category = "Chain")
    EKMSpineFollowSolverMode SolverMode = EKMSpineFollowSolverMode::Legacy;

    UPROPERTY(EditAnywhere, Category = "Target IK", meta = (ClampMin = "0.0"))
    float BaseFollowSpeed = 2.0f;

    UPROPERTY(EditAnywhere, Category = "Target IK", meta = (ClampMin = "1", ClampMax = "32"))
    int32 IKIterations = 8;

    UPROPERTY(EditAnywhere, Category = "Target IK", meta = (ClampMin = "0.01"))
    float IKTolerance = 0.5f;

    // Reverse history only: keep a small reach reserve when the fixed base cannot reach the head.
    UPROPERTY(EditAnywhere, Category = "Reverse History", meta = (ClampMin = "0.0", ClampMax = "0.2"))
    float ReverseReachReserve = 0.02f;

    // Sample ahead of the source using its last movement tangent.
    UPROPERTY(EditAnywhere, Category = "Path")
    bool FollowAhead = false;

    UPROPERTY(EditAnywhere, Category = "Rotation")
    EKMSpineFollowRotationMode RotationMode = EKMSpineFollowRotationMode::SurfaceNormal;

    // Maximum world-space steering turn rate (degrees per second). Zero disables the limit.
    UPROPERTY(EditAnywhere, Category = "Rotation", meta = (ClampMin = "0.0"))
    float ForwardTurnSpeed = 90.0f;

    // Exponential steering response (1/sec). Zero disables this smoothing.
    UPROPERTY(EditAnywhere, Category = "Rotation", meta = (ClampMin = "0.0"))
    float ForwardBlendSpeed = 10.0f;

    // Accumulated anchor displacement needed to update automatic steering (cm).
    UPROPERTY(EditAnywhere, Category = "Path", meta = (ClampMin = "0.1"))
    float MinForwardSampleDistance = 2.0f;

    // Dorsal direction in the skeletal mesh reference-pose component space.
    UPROPERTY(EditAnywhere, Category = "Rotation")
    FVector ReferenceUp = FVector::UpVector;
};

struct FKMSpineFollowPathPoint
{
    FVector Position = FVector::ZeroVector;
    FVector Normal = FVector::UpVector;
    FVector Tangent = FVector::ZeroVector;
};

struct FKMSpineFollowChainRuntime
{
    TArray<FCompactPoseBoneIndex> BoneIndices;
    FCompactPoseBoneIndex SourceIndex = FCompactPoseBoneIndex(INDEX_NONE);
    TArray<FKMSpineFollowPathPoint> History;
    TArray<FVector> LocalUpDirections;
    TArray<FTransform> InputTransforms;
    FVector PreviousAnchor = FVector::ZeroVector;
    FVector ForwardDirection = FVector::ZeroVector;
    FVector ForwardSampleAnchor = FVector::ZeroVector;
    FVector MeasuredForward = FVector::ZeroVector;
    FVector AnchorNormal = FVector::UpVector;
    FVector IKBaseDirection = FVector::ZeroVector;
    TArray<FVector> IKPositions;
    TArray<double> IKLengths;
    TArray<FKMSpineFollowPathPoint> HeadHistory;
    TArray<FVector> HeadSampleNormals;
    FVector VirtualHead = FVector::ZeroVector;
    FVector PreviousMotionOrigin = FVector::ZeroVector;
    bool HeadHistoryInitialized = false;
    bool PathInitialized = false;
    bool HasMoved = false;

    void ResetPath()
    {
        History.Reset();
        HeadHistory.Reset();
        HeadSampleNormals.Reset();
        VirtualHead = FVector::ZeroVector;
        PreviousMotionOrigin = FVector::ZeroVector;
        HeadHistoryInitialized = false;
        PreviousAnchor = FVector::ZeroVector;
        ForwardDirection = FVector::ZeroVector;
        ForwardSampleAnchor = FVector::ZeroVector;
        MeasuredForward = FVector::ZeroVector;
        AnchorNormal = FVector::UpVector;
        IKBaseDirection = FVector::ZeroVector;
        IKPositions.Reset();
        IKLengths.Reset();
        PathInitialized = false;
        HasMoved = false;
    }
};

USTRUCT(BlueprintInternalUseOnly)
struct KMGAME_API FKMAnimNode_SpineFollow : public FAnimNode_SkeletalControlBase
{
    GENERATED_BODY()

public:

    UPROPERTY(EditAnywhere, Category = "Chains")
    TArray<FKMSpineFollowChain> Chains;

    // Outward contact normal at the driving anchor, in world space.
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Rotation", meta = (PinShownByDefault))
    FVector SurfaceNormal = FVector::UpVector;

    // Optional world-space steering direction for forward chains.
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Path", meta = (PinShownByDefault))
    FVector ForwardDirection = FVector::ZeroVector;

    // Optional world-space effector. Explicit enable permits the world origin.
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Target IK", meta = (PinHiddenByDefault))
    bool UseHeadTarget = false;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Target IK", meta = (PinHiddenByDefault))
    FVector HeadTargetLocation = FVector::ZeroVector;

    // Zero uses the filtered steering direction. World space.
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Target IK", meta = (PinHiddenByDefault))
    FVector HeadTargetDirection = FVector::ZeroVector;

    UPROPERTY(EditAnywhere, Category = "Rotation")
    FVector FixedUp = FVector::UpVector;

    // None: each chain records its own StartBone.
    UPROPERTY(EditAnywhere, Category = "Path")
    FBoneReference PathSourceBone;

    UPROPERTY(EditAnywhere, Category = "Path", meta = (ClampMin = "0.1"))
    float SampleDistance = 5.0f;

    UPROPERTY(EditAnywhere, Category = "Path", meta = (ClampMin = "1.0"))
    float TeleportDistance = 500.0f;

    UPROPERTY(EditAnywhere, Category = "Path", meta = (ClampMin = "32", ClampMax = "8192"))
    int32 MaxHistoryPoints = 2048;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Path", meta = (PinHiddenByDefault))
    bool ResetPath = false;

    // Follow world path Z; preserve the incoming anatomical height profile relative to the head.
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Path", meta = (PinHiddenByDefault))
    bool FollowExternalPathHeight = true;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Path", meta = (PinHiddenByDefault))
    bool PreserveExternalPoseHeightProfile = true;

    // Integrated lateral wave for ExternalPathHistory.
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "External Wave", meta = (PinHiddenByDefault))
    bool EnableExternalWave = false;

    // Maximum lateral displacement in world centimeters.
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "External Wave", meta = (ClampMin = "0.0", PinHiddenByDefault))
    float ExternalWaveAmplitude = 5.0f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "External Wave", meta = (ClampMin = "1.0", PinHiddenByDefault))
    float ExternalWaveLength = 250.0f;

    // Cycles per second, travelling from head towards tail.
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "External Wave", meta = (ClampMin = "0.0", PinHiddenByDefault))
    float ExternalWaveFrequency = 0.8f;

    // Fade displacement in behind the head, keeping the head on the path.
    UPROPERTY(EditAnywhere, Category = "External Wave", meta = (ClampMin = "1.0"))
    float ExternalWaveHeadFadeDistance = 100.0f;

    UPROPERTY(EditAnywhere, Category = "Debug")
    bool DrawExternalPathDebug = false;

public:

    virtual void Initialize_AnyThread(const FAnimationInitializeContext& context) override;
    virtual void GatherDebugData(FNodeDebugData& debugData) override;
    virtual bool HasPreUpdate() const override;
    virtual void PreUpdate(const UAnimInstance* animInstance) override;

protected:

    virtual void UpdateInternal(const FAnimationUpdateContext& context) override;
    virtual void InitializeBoneReferences(const FBoneContainer& requiredBones) override;
    virtual bool IsValidToEvaluate(const USkeleton* skeleton, const FBoneContainer& requiredBones) override;
    virtual void EvaluateSkeletalControl_AnyThread(
        FComponentSpacePoseContext& output,
        TArray<FBoneTransform>& outBoneTransforms) override;

private:

    bool IsForwardChain(const FKMSpineFollowChain& chain) const;
    void KMSpineFollowNormalizeUp(const FVector& normal, const FVector& fallback, FVector& outNormal) const;
    FVector Perpendicular(const FVector& direction) const;
    FVector InterpolateNormal(const FVector& from, const FVector& to, const FVector& tangent, double alpha) const;
    FTransform ReferenceComponentTransform(FCompactPoseBoneIndex boneIndex, const FBoneContainer& requiredBones) const;

    struct FExternalPathCursor;

    struct FExternalDebugPoint
    {
        FVector Position;
        FColor Color;
        float Radius;
    };

    // Previous completed animation evaluation, consumed in game-thread PreUpdate.
    TArray<FExternalDebugPoint> ExternalDebugPoints;
    FVector ExternalDebugRootTarget = FVector::ZeroVector;

    TArray<FKMSpineFollowChainRuntime> RuntimeChains;
    float PendingDeltaTime = 0.0f;
    double ExternalWavePhase = 0.0;

    // Game-thread snapshot of the mover's world path. Oldest to newest.
    TArray<FKMSpineFollowPathPoint> ExternalHistory;
    FVector ExternalHeadDirection = FVector::ForwardVector;

    void EvaluateExternalChains(
        FComponentSpacePoseContext& output,
        const FTransform& componentTransform,
        TArray<FBoneTransform>& outBoneTransforms);

    bool BuildChain(
        FKMSpineFollowChain& chain,
        FKMSpineFollowChainRuntime& runtime,
        const FBoneContainer& requiredBones);

    void InitializePath(
        const FKMSpineFollowChain& chain,
        FKMSpineFollowChainRuntime& runtime,
        const FTransform& componentTransform,
        const FVector& anchor,
        const FVector& normal) const;

    void RecordPath(FKMSpineFollowChainRuntime& runtime, const FVector& anchor, const FVector& normal) const;

    FKMSpineFollowPathPoint SamplePath(
        const FKMSpineFollowChainRuntime& runtime,
        const FVector& anchor,
        double distance) const;

    void EvaluateReversePathHistory(
        const FKMSpineFollowChain& chain,
        FKMSpineFollowChainRuntime& runtime,
        const FTransform& componentTransform,
        float deltaTime,
        float weight,
        TArray<FBoneTransform>& outBoneTransforms) const;

    void EvaluateTargetIK(
        const FKMSpineFollowChain& chain,
        FKMSpineFollowChainRuntime& runtime,
        const FTransform& componentTransform,
        float deltaTime,
        float weight,
        TArray<FBoneTransform>& outBoneTransforms) const;

    void EvaluateChain(
        const FKMSpineFollowChain& chain,
        FKMSpineFollowChainRuntime& runtime,
        FComponentSpacePoseContext& output,
        const FTransform& componentTransform,
        float deltaTime,
        TArray<FBoneTransform>& outBoneTransforms) const;
};
