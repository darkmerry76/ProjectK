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
};

// Free motion is independent of collision. Never feed the contact-corrected
// direction back into the free motion filter.
struct FKMAppendageLinkState
{
    FVector DirectionWorld = FVector::ZeroVector;
    FKMAppendageContactState VisibleContact;
    FKMAppendageContactState DesiredContact;
    FKMAppendageContactState MotionContact;
};

// Temporary contact plane in component space, used only by the solver.
struct FKMAppendageContactPlane
{
    FVector Point = FVector::ZeroVector;
    FVector Normal = FVector::ZeroVector;
    double Weight = 0.0;
    double PatchRadiusSquared = 0.0;
    int32 LinkIndex = INDEX_NONE;
};

struct FKMAppendageChainState
{
    TArray<FCompactPoseBoneIndex> Bones;
    TArray<FKMAppendageLinkState> Links;
    TArray<FTransform> Input;
    TArray<FVector> Positions;
    TArray<FVector> DesiredPositions;
    TArray<double> Lengths;
    TArray<double> BendCosines;
    TArray<double> ContactInfluences;
    TArray<FKMAppendageContactPlane> ContactPlanes;

    // Completed evaluation's query endpoints, consumed only in PreUpdate.
    TArray<FVector> ProbeEnds;
    TArray<FVector> PreviousWorldPositions;
    TArray<FVector> PreviousRootLocalDirections;
    TArray<FVector> SeedDirections;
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

    // When evaluation actually runs on the game thread, query the current
    // incoming pose (after SpineFollow). Parallel evaluation uses cached queries.
    UPROPERTY(EditAnywhere, Category = "Collision")
    bool bIsSameFrameCollisionEnabled = true;

    UPROPERTY(EditAnywhere, Category = "Collision")
    bool bIsDrawCollisionDebug = false;

    UPROPERTY(EditAnywhere, Category = "Collision")
    bool bIsTraceComplex = false;

    // Same sphere radius for every link, in world centimeters.
    UPROPERTY(EditAnywhere, Category = "Collision", meta = (ClampMin = "0.1"))
    float CollisionRadius = 1.0f;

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
    void EvaluateChain(FKMAppendageChainState& state, int32 chainIndex,
        FComponentSpacePoseContext& output, const FTransform& meshWorld,
        double deltaTime, const USkeletalMeshComponent* sameFrameMesh,
        TArray<FBoneTransform>& outBoneTransforms);

    TArray<FKMAppendageChainState> RuntimeChains;
    TWeakObjectPtr<USkeletalMeshComponent> QueryMesh;
    bool bIsUsingSameFrameCollision = false;
    double PendingDeltaTime = 0.0;
    double Phase = 0.0;
};
