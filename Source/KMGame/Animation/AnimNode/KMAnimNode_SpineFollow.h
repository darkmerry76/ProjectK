#pragma once

#include "CoreMinimal.h"
#include "Math/Box.h"
#include "BoneControllers/AnimNode_SkeletalControlBase.h"
#include "KMAnimNode_SpineFollow.generated.h"

USTRUCT(BlueprintType)
struct FKMSpineFollowChain
{
    GENERATED_USTRUCT_BODY()

    UPROPERTY(EditAnywhere, Category = "Chain")
    FName ChainName;

    UPROPERTY(EditAnywhere, Category = "Chain")
    FBoneReference StartBone;

    UPROPERTY(EditAnywhere, Category = "Chain")
    FBoneReference EndBone;

    UPROPERTY(EditAnywhere, Category = "Path")
    bool FollowAhead = false;

    UPROPERTY(EditAnywhere, Category = "Rotation")
    FVector ReferenceUp = FVector::UpVector;
};

struct FKMSpineFollowPathPoint
{
    FVector Position = FVector::ZeroVector;
    FVector Normal = FVector::UpVector;
};

struct FKMSpineFollowLinkRuntime
{
    FQuat WorldFrame = FQuat::Identity;
    FQuat IntermediateWorldFrame = FQuat::Identity;
    FVector PreviousWorldPosition = FVector::ZeroVector;
    bool bIsPositionValid = false;
    bool bIsValid = false;
    bool bIsBlending = false;
    bool bIsPreviousSurface = false;
};

struct FKMSpineFollowChainRuntime
{
    TArray<FCompactPoseBoneIndex> BoneIndices;
    TArray<FVector> LocalUpDirections;
    TArray<FTransform> InputTransforms;
    TArray<FVector> InputWorldPositions;
    TArray<double> InputLinkLengths;
    TArray<FKMSpineFollowLinkRuntime> ExternalLinks;

    FQuat ExternalSurfaceHeadWorldRotation = FQuat::Identity;
    FVector ExternalSurfaceHeadWorldPosition = FVector::ZeroVector;
    bool bIsHeadRotationValid = false;
    bool bIsPreviousHeadSurfaceActive = false;
    bool bIsHeadReturnPending = false;

    void ResetPath()
    {
        ExternalLinks.Reset();
        ExternalSurfaceHeadWorldRotation = FQuat::Identity;
        ExternalSurfaceHeadWorldPosition = FVector::ZeroVector;
        bIsHeadRotationValid = false;
        bIsPreviousHeadSurfaceActive = false;
        bIsHeadReturnPending = false;
    }
};

USTRUCT(BlueprintInternalUseOnly)
struct KMGAME_API FKMAnimNode_SpineFollow : public FAnimNode_SkeletalControlBase
{
    GENERATED_USTRUCT_BODY()

public:
    UPROPERTY(EditAnywhere, Category = "Chains")
    TArray<FKMSpineFollowChain> Chains;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Path", meta = (PinHiddenByDefault))
    bool ResetPath = false;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "External Wave", meta = (PinHiddenByDefault))
    bool EnableExternalWave = false;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "External Wave", meta = (ClampMin = "0.0", PinHiddenByDefault))
    float ExternalWaveAmplitude = 5.0f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "External Wave", meta = (ClampMin = "1.0", PinHiddenByDefault))
    float ExternalWaveLength = 250.0f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "External Wave", meta = (ClampMin = "0.0", PinHiddenByDefault))
    float ExternalWaveFrequency = 0.8f;

    UPROPERTY(EditAnywhere, Category = "External Wave", meta = (ClampMin = "1.0"))
    float ExternalWaveHeadFadeDistance = 100.0f;

    UPROPERTY(EditAnywhere, Category = "Surface Rotation", meta = (ClampMin = "0.0", ClampMax = "200.0"))
    float SurfaceNormalBlendDistance = 35.0f;

    UPROPERTY(EditAnywhere, Category = "Surface Rotation", meta = (ClampMin = "0.0", ClampMax = "3600.0"))
    float SurfaceHeadTurnSpeed = 900.0f;

    UPROPERTY(EditAnywhere, Category = "Self Overlap", meta = (DisplayName = "Enable Self Overlap"))
    bool bIsSelfOverlapEnabled = false;

    UPROPERTY(EditAnywhere, Category = "Self Overlap", meta = (ClampMin = "1.0"))
    float BodyRadius = 40.0f;

    UPROPERTY(EditAnywhere, Category = "Self Overlap", meta = (ClampMin = "0.0"))
    float OverlapClearance = 5.0f;

    UPROPERTY(EditAnywhere, Category = "Self Overlap", meta = (ClampMin = "1.0"))
    float OverlapBlendDistance = 180.0f;

    UPROPERTY(EditAnywhere, Category = "Self Overlap", meta = (ClampMin = "0.0"))
    float OverlapResponseSpeed = 18.0f;

    virtual void Initialize_AnyThread(const FAnimationInitializeContext& context) override;
    virtual bool HasPreUpdate() const override;
    virtual void PreUpdate(const UAnimInstance* animInstance) override;

protected:
    virtual void UpdateInternal(const FAnimationUpdateContext& context) override;
    virtual void InitializeBoneReferences(const FBoneContainer& requiredBones) override;
    virtual bool IsValidToEvaluate(const USkeleton* skeleton, const FBoneContainer& requiredBones) override;
    virtual void EvaluateSkeletalControl_AnyThread(FComponentSpacePoseContext& output, TArray<FBoneTransform>& outBoneTransforms) override;

private:
    void NormalizeUp(const FVector& normal, const FVector& fallback, FVector& outNormal) const;
    FVector Perpendicular(const FVector& direction) const;
    FVector InterpolateNormal(const FVector& from, const FVector& to, const FVector& tangent, double alpha) const;
    FTransform ReferenceComponentTransform(FCompactPoseBoneIndex boneIndex, const FBoneContainer& requiredBones) const;

    struct FExternalPathCursor;

    TArray<FKMSpineFollowChainRuntime> RuntimeChains;
    float PendingDeltaTime = 0.0f;
    double ExternalWavePhase = 0.0;

    TArray<FKMSpineFollowPathPoint> ExternalHistory;

    TArray<double> ExternalArcLengths;
    TArray<FVector> ExternalNormalIntegrals;
    FVector ExternalHeadDirection = FVector::ForwardVector;
    FVector PreviousExternalHeadPosition = FVector::ZeroVector;
    bool bIsHeadPositionValid = false;

    bool bIsExternalSurfacePath = false;
    bool bIsExternalSurfaceHeadActive = false;

    void BuildExternalSurfaceNormalIntegral();
    FVector EvaluateExternalNormalIntegral(double distance) const;
    FVector GetBlendedExternalSurfaceNormal(double distanceFromHead, const FVector& fallback) const;
    FVector ResolveSurfaceRotationUp(const FVector& forward, const FVector& normal, const FVector& stableUp, const FVector& adjacentNormal) const;
    FQuat LimitExternalHeadRotation(FKMSpineFollowChainRuntime& runtime, const FQuat& desiredWorld,
        const FVector& positionWorld, float deltaTime, bool bSurfaceRotation) const;
    FVector LimitExternalJointPosition(const FVector& parent, const FVector& targetDirection,
        const FVector& previousPosition, const FVector& up, double length, double maxStep) const;
    FQuat BlendExternalLinkFrame(FKMSpineFollowLinkRuntime& runtime, const FVector& direction,
        const FVector& normal, const FVector& adjacentNormal, bool bSurface, double decay, double springStep) const;

    struct FSelfOverlapJoint
    {
        int32 OutputIndex = INDEX_NONE;
        int32 RotationNeighbor = INDEX_NONE;
        bool bIsNextSegmentValid = false;
        FVector WorldNormal = FVector::UpVector;
    };

    struct FSelfOverlapContact
    {
        int32 UpperKey = INDEX_NONE;
        int32 LowerKey = INDEX_NONE;

        bool Matches(int32 upperKey, int32 lowerKey) const
        {
            return UpperKey == upperKey && LowerKey == lowerKey;
        }
    };

    struct FSelfOverlapSegment
    {
        FVector Midpoint;
        FVector Up;
        bool bIsValid;
    };

    struct FSelfOverlapScratch
    {
        TArray<FSelfOverlapContact> NextContacts;
        TArray<FVector> Base;
        TArray<FVector> Normals;
        TArray<double> Arc;
        TArray<FSelfOverlapSegment> Segments;
        TArray<FBox> BlockBounds;
        TArray<double> DesiredHeights;
        TArray<double> AppliedHeights;
        TArray<FVector> Lifted;
        TArray<FVector> Corrected;
        TMap<int32, double> NextHeights;
    };

    FSelfOverlapScratch OverlapScratch;
    TArray<FSelfOverlapContact> SelfOverlapContacts;
    TMap<int32, double> SelfOverlapHeights;

    void ResetSelfOverlap();

    void ResolveSelfOverlap(const FTransform& componentTransform, float deltaTime,
        const TArray<FSelfOverlapJoint>& joints, TArray<FBoneTransform>& outBoneTransforms);

    struct FExternalSolveContext;
    struct FExternalChainWork
    {
        int32 ChainIndex = INDEX_NONE;
        int32 Count = 0;
        int32 VisualHeadIndex = INDEX_NONE;
        bool bIsReverse = false;
        bool bIsSurfaceRotation = false;
        TArray<FVector> Positions;
        TArray<FVector> Normals;
        TArray<FVector> OverlapNormals;
    };

    FExternalChainWork ChainWork;
    TArray<FSelfOverlapJoint> OverlapJoints;

    bool PrepareExternalChains(FComponentSpacePoseContext& output, const FTransform& componentTransform, int32& frontIndex, int32& rearIndex);
    void PrepareExternalSolveContext(FExternalSolveContext& context);
    void EvaluateExternalChain(FExternalSolveContext& context, int32 chainIndex, bool bReverse, TArray<FBoneTransform>& outBoneTransforms);
    void SampleExternalChainPath(FExternalSolveContext& context, FExternalChainWork& work);
    void FilterExternalChainPositions(FExternalSolveContext& context, FExternalChainWork& work);
    void WriteExternalChainPose(FExternalSolveContext& context, FExternalChainWork& work, TArray<FBoneTransform>& outBoneTransforms);
    void CaptureExternalOverlapJoints(const FExternalChainWork& work, int32 overlapOutputStart);

    void EvaluateExternalChains(FComponentSpacePoseContext& output, const FTransform& componentTransform, float deltaTime,
        TArray<FBoneTransform>& outBoneTransforms);

    bool BuildChain(FKMSpineFollowChain& chain, FKMSpineFollowChainRuntime& runtime, const FBoneContainer& requiredBones);
};
