#pragma once

#include "CoreMinimal.h"
#include "BoneControllers/AnimNode_SkeletalControlBase.h"
#include "Curves/CurveFloat.h"
#include "KMAnimNode_SpineWave.generated.h"

// 회전축별 파동 설정
USTRUCT(BlueprintType)
struct FKMSpineWaveChannel
{
    GENERATED_BODY()

    UPROPERTY(EditAnywhere, Category = "Wave")
    bool Enabled = false;

    UPROPERTY(EditAnywhere, Category = "Wave")
    float Amplitude = 5.0f;

    UPROPERTY(EditAnywhere, Category = "Wave",
        meta = (ClampMin = "0.0"))
    float Frequency = 1.0f;

    UPROPERTY(EditAnywhere, Category = "Wave")
    float PhasePerBone = 30.0f;

    UPROPERTY(EditAnywhere, Category = "Wave")
    float PhaseOffset = 0.0f;

    UPROPERTY(EditAnywhere, Category = "Wave",
        meta = (ClampMin = "0.0", ClampMax = "180.0"))
    float MaxAngle = 45.0f;
    
    UPROPERTY(EditAnywhere, Category = "Wave")
    float BendAngle = 0.0f;

    UPROPERTY(EditAnywhere, Category = "Wave", meta = (ClampMin = "0.0"))
    float BlendSpeed = 5.0f;
};

struct FKMSpineWaveChannelRuntime
{
    float CurrentAmplitude = 0.0f;
    float CurrentFrequency = 0.0f;
    float CurrentBendAngle = 0.0f;

    double TimePhase = 0.0;

    bool Initialized = false;

    void Reset()
    {
        CurrentAmplitude = 0.0f;
        CurrentFrequency = 0.0f;
        CurrentBendAngle = 0.0f;

        TimePhase = 0.0;

        Initialized = false;
    }
};

// 척추 체인 설정
USTRUCT(BlueprintType)
struct FKMSpineWaveChain
{
    GENERATED_BODY()

    UPROPERTY(EditAnywhere, Category = "Chain")
    FName ChainName;

    UPROPERTY(EditAnywhere, Category = "Chain")
    FBoneReference StartBone;

    UPROPERTY(EditAnywhere, Category = "Chain")
    FBoneReference EndBone;

    UPROPERTY(EditAnywhere, Category = "Chain")
    bool ReverseWave = false;

    UPROPERTY(EditAnywhere, Category = "Chain")
    bool AffectStartBone = true;

    UPROPERTY(EditAnywhere, Category = "Chain",
        meta = (ClampMin = "0.0", ClampMax = "1.0"))
    float Weight = 1.0f;

    UPROPERTY(EditAnywhere, Category = "Wave")
    FKMSpineWaveChannel WaveX;

    UPROPERTY(EditAnywhere, Category = "Wave")
    FKMSpineWaveChannel WaveY;

    UPROPERTY(EditAnywhere, Category = "Wave")
    FKMSpineWaveChannel WaveZ;

    UPROPERTY(EditAnywhere, Category = "Distribution")
    FRuntimeFloatCurve AmplitudeCurve;
    
    UPROPERTY(EditAnywhere, Category = "Wave")
    FVector BendOffsetScale = FVector::OneVector;

};

// 척추 체인 런타임 캐시
struct FKMSpineWaveChainRuntime
{
    TArray<FCompactPoseBoneIndex> BoneIndices;

    TArray<float> NormalizedDistances;

    TArray<float> ReferenceBoneLengths;

    float TotalLength = 0.0f;
    
    FKMSpineWaveChannelRuntime WaveX;
    FKMSpineWaveChannelRuntime WaveY;
    FKMSpineWaveChannelRuntime WaveZ;

    bool Valid = false;

    void Reset()
    {
        BoneIndices.Reset();
        NormalizedDistances.Reset();
        ReferenceBoneLengths.Reset();

        TotalLength = 0.0f;
        Valid = false;
        
        WaveX.Reset();
        WaveY.Reset();
        WaveZ.Reset();
    }
};

// 실제 AnimNode
USTRUCT(BlueprintInternalUseOnly)
struct KMGAME_API FKMAnimNode_SpineWave
    : public FAnimNode_SkeletalControlBase
{
    GENERATED_BODY()

public:

    UPROPERTY(EditAnywhere, Category = "Chains")
    TArray<FKMSpineWaveChain> Chains;

    UPROPERTY(EditAnywhere, BlueprintReadWrite,
        Category = "Wave",
        meta = (PinShownByDefault))
    float AmplitudeMultiplier = 1.0f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite,
        Category = "Wave",
        meta = (PinShownByDefault))
    float FrequencyMultiplier = 1.0f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite,
        Category = "Wave",
        meta = (PinShownByDefault))
    FVector BendOffset = FVector::ZeroVector;

    UPROPERTY(EditAnywhere, BlueprintReadWrite,
        Category = "Time",
        meta = (PinHiddenByDefault))
    float PlayRate = 1.0f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite,
        Category = "Time",
        meta = (PinHiddenByDefault))
    bool FreezeWave = false;
    
    UPROPERTY(EditAnywhere, Category = "Debug")
    bool DrawDebug = false;

public:

    virtual void Initialize_AnyThread(
        const FAnimationInitializeContext& context
    ) override;

    virtual void GatherDebugData(
        FNodeDebugData& debugData
    ) override;

protected:

    virtual void InitializeBoneReferences(
        const FBoneContainer& requiredBones
    ) override;

    virtual bool IsValidToEvaluate(
        const USkeleton* skeleton,
        const FBoneContainer& requiredBones
    ) override;

    virtual void UpdateInternal(
        const FAnimationUpdateContext& context
    ) override;

    virtual void EvaluateSkeletalControl_AnyThread(
        FComponentSpacePoseContext& output,
        TArray<FBoneTransform>& outBoneTransforms
    ) override;

private:

    TArray<FKMSpineWaveChainRuntime> RuntimeChains;

    double AccumulatedTime = 0.0;

private:

    bool BuildChain(
        FKMSpineWaveChain& chain,
        FKMSpineWaveChainRuntime& runtime,
        const FBoneContainer& requiredBones
    );


    void EvaluateChain(
        const FKMSpineWaveChain& chain,
        const FKMSpineWaveChainRuntime& runtime,
        FComponentSpacePoseContext& output,
        TArray<FBoneTransform>& outBoneTransforms
    ) const;
    
    void UpdateWaveChannel(
        const FKMSpineWaveChannel& channel,
        FKMSpineWaveChannelRuntime& runtime,
        float bendOffset,
        float deltaTime);
    
    float EvaluateWaveChannel(
        const FKMSpineWaveChannel& channel,
        const FKMSpineWaveChannelRuntime& runtime,
        float bonePhase,
        float boneWeight) const;
};