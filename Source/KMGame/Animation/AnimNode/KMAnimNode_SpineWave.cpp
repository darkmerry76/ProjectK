#include "KMAnimNode_SpineWave.h"

#include "Animation/AnimInstanceProxy.h"
#include "Animation/AnimNodeBase.h"
#include "BoneContainer.h"
#include "BonePose.h"
#include "Algo/Reverse.h"

//////////////////////////////////////////////////////////////////////////
// Initialize

void FKMAnimNode_SpineWave::Initialize_AnyThread(
    const FAnimationInitializeContext& context)
{
    FAnimNode_SkeletalControlBase::Initialize_AnyThread(context);

    AccumulatedTime = 0.0;
}

//////////////////////////////////////////////////////////////////////////
// Initialize Bone References

void FKMAnimNode_SpineWave::InitializeBoneReferences(
    const FBoneContainer& requiredBones)
{
    RuntimeChains.Reset();
    RuntimeChains.SetNum(Chains.Num());

    TSet<int32> usedBoneIndices;

    for (int32 chainIndex = 0;
        chainIndex < Chains.Num();
        ++chainIndex)
    {
        FKMSpineWaveChain& chain = Chains[chainIndex];

        FKMSpineWaveChainRuntime& runtime =
            RuntimeChains[chainIndex];

        if (!BuildChain(chain, runtime, requiredBones))
        {
            continue;
        }

        // Reject overlapping chains.
        bool bOverlapping = false;

        for (const FCompactPoseBoneIndex& boneIndex :
            runtime.BoneIndices)
        {
            if (usedBoneIndices.Contains(boneIndex.GetInt()))
            {
                bOverlapping = true;
                break;
            }
        }

        if (bOverlapping)
        {
            runtime.Reset();
            continue;
        }

        for (const FCompactPoseBoneIndex& boneIndex :
            runtime.BoneIndices)
        {
            usedBoneIndices.Add(boneIndex.GetInt());
        }
    }
}

//////////////////////////////////////////////////////////////////////////
// Build Chain

bool FKMAnimNode_SpineWave::BuildChain(
    FKMSpineWaveChain& chain,
    FKMSpineWaveChainRuntime& runtime,
    const FBoneContainer& requiredBones)
{
    runtime.Reset();

    chain.StartBone.Initialize(requiredBones);
    chain.EndBone.Initialize(requiredBones);

    if (!chain.StartBone.IsValidToEvaluate(requiredBones) ||
        !chain.EndBone.IsValidToEvaluate(requiredBones))
    {
        return false;
    }

    const FCompactPoseBoneIndex startIndex =
        chain.StartBone.GetCompactPoseIndex(requiredBones);

    const FCompactPoseBoneIndex endIndex =
        chain.EndBone.GetCompactPoseIndex(requiredBones);

    FCompactPoseBoneIndex currentIndex = endIndex;

    bool bFoundStart = false;

    // Traverse from EndBone toward StartBone.
    while (currentIndex.GetInt() != INDEX_NONE)
    {
        runtime.BoneIndices.Add(currentIndex);

        if (currentIndex == startIndex)
        {
            bFoundStart = true;
            break;
        }

        currentIndex =
            requiredBones.GetParentBoneIndex(currentIndex);
    }

    // StartBone must be an ancestor of EndBone.
    if (!bFoundStart)
    {
        runtime.Reset();
        return false;
    }

    // Convert to parent -> child order.
    Algo::Reverse(runtime.BoneIndices);

    const int32 numBones = runtime.BoneIndices.Num();

    if (numBones == 0)
    {
        runtime.Reset();
        return false;
    }

    runtime.ReferenceBoneLengths.SetNumZeroed(numBones);
    runtime.NormalizedDistances.SetNumZeroed(numBones);

    float accumulatedDistance = 0.0f;

    for (int32 index = 1; index < numBones; ++index)
    {
        const FCompactPoseBoneIndex boneIndex =
            runtime.BoneIndices[index];

        const FTransform& refTransform =
            requiredBones.GetRefPoseTransform(boneIndex);

        const float boneLength =
            static_cast<float>(
                refTransform.GetTranslation().Size());

        runtime.ReferenceBoneLengths[index] = boneLength;

        accumulatedDistance += boneLength;

        runtime.NormalizedDistances[index] =
            accumulatedDistance;
    }

    runtime.TotalLength = accumulatedDistance;

    // Normalize chain distances to 0 ~ 1.
    if (runtime.TotalLength > KINDA_SMALL_NUMBER)
    {
        const float invLength =
            1.0f / runtime.TotalLength;

        for (float& distance : runtime.NormalizedDistances)
        {
            distance *= invLength;
        }
    }
    else if (numBones > 1)
    {
        // Fallback for zero-length chains.
        for (int32 index = 0; index < numBones; ++index)
        {
            runtime.NormalizedDistances[index] =
                static_cast<float>(index) /
                static_cast<float>(numBones - 1);
        }
    }

    runtime.Valid = true;

    return true;
}

//////////////////////////////////////////////////////////////////////////
// Validation

bool FKMAnimNode_SpineWave::IsValidToEvaluate(
    const USkeleton* skeleton,
    const FBoneContainer& requiredBones)
{
    if (RuntimeChains.Num() != Chains.Num())
    {
        return false;
    }

    for (const FKMSpineWaveChainRuntime& runtime :
        RuntimeChains)
    {
        if (runtime.Valid &&
            runtime.BoneIndices.Num() > 0)
        {
            return true;
        }
    }

    return false;
}

//////////////////////////////////////////////////////////////////////////
// Update

void FKMAnimNode_SpineWave::UpdateInternal(
    const FAnimationUpdateContext& context)
{
    FAnimNode_SkeletalControlBase::UpdateInternal(context);

    const float deltaTime =
        context.GetDeltaTime();
    
    if (RuntimeChains.Num() != Chains.Num())
    {
        return;
    }

    for (int32 chainIndex = 0;
         chainIndex < Chains.Num();
         ++chainIndex)
    {
        const FKMSpineWaveChain& chain =
            Chains[chainIndex];

        FKMSpineWaveChainRuntime& runtime =
            RuntimeChains[chainIndex];

        if (!runtime.Valid)
        {
            continue;
        }
        UpdateWaveChannel(
            chain.WaveX,
            runtime.WaveX,
            BendOffset.X * chain.BendOffsetScale.X,
            deltaTime);

        UpdateWaveChannel(
            chain.WaveY,
            runtime.WaveY,
            BendOffset.Y * chain.BendOffsetScale.Y,
            deltaTime);

        UpdateWaveChannel(
            chain.WaveZ,
            runtime.WaveZ,
            BendOffset.Z * chain.BendOffsetScale.Z,
            deltaTime);
    }

    if (!FreezeWave)
    {
        AccumulatedTime += deltaTime * PlayRate;
    }
}

void FKMAnimNode_SpineWave::UpdateWaveChannel(
    const FKMSpineWaveChannel& channel,
    FKMSpineWaveChannelRuntime& runtime,
    float bendOffset,
    float deltaTime)
{
    const float targetAmplitude =
        channel.Enabled
            ? channel.Amplitude * AmplitudeMultiplier
            : 0.0f;

    const float targetFrequency =
        FMath::Max(
            0.0f,
            channel.Frequency * FrequencyMultiplier);

    const float targetBendAngle =
        channel.Enabled
            ? channel.BendAngle + bendOffset
            : 0.0f;

    const float blendSpeed =
        FMath::Max(0.0f, channel.BlendSpeed);

    if (!runtime.Initialized || blendSpeed <= 0.0f)
    {
        runtime.CurrentAmplitude = targetAmplitude;
        runtime.CurrentFrequency = targetFrequency;
        runtime.CurrentBendAngle = targetBendAngle;

        runtime.Initialized = true;
    }
    else
    {
        const float blendAlpha =
            1.0f - FMath::Exp(-blendSpeed * deltaTime);

        runtime.CurrentAmplitude =
            FMath::Lerp(
                runtime.CurrentAmplitude,
                targetAmplitude,
                blendAlpha);

        runtime.CurrentFrequency =
            FMath::Lerp(
                runtime.CurrentFrequency,
                targetFrequency,
                blendAlpha);

        runtime.CurrentBendAngle =
            FMath::Lerp(
                runtime.CurrentBendAngle,
                targetBendAngle,
                blendAlpha);
    }

    if (!FreezeWave)
    {
        runtime.TimePhase +=
            2.0 * PI *
            runtime.CurrentFrequency *
            deltaTime *
            PlayRate;

        runtime.TimePhase =
            FMath::Fmod(runtime.TimePhase, 2.0 * PI);
    }
}

//////////////////////////////////////////////////////////////////////////
// Evaluate Wave Channel

float FKMAnimNode_SpineWave::EvaluateWaveChannel(
    const FKMSpineWaveChannel& channel,
    const FKMSpineWaveChannelRuntime& runtime,
    float bonePhase,
    float boneWeight) const
{
    if (!runtime.Initialized)
    {
        return 0.0f;
    }

    if (FMath::IsNearlyZero(boneWeight))
    {
        return 0.0f;
    }

    const double spatialPhase =
        FMath::DegreesToRadians(
            static_cast<double>(bonePhase) *
            channel.PhasePerBone);

    const double offsetPhase =
        FMath::DegreesToRadians(
            static_cast<double>(channel.PhaseOffset));

    const double finalPhase =
        runtime.TimePhase -
        spatialPhase +
        offsetPhase;

    const float waveValue =
        static_cast<float>(
            FMath::Sin(finalPhase));

    const float waveAngle =
        runtime.CurrentAmplitude * waveValue;

    const float bendAngle =
        runtime.CurrentBendAngle;

    const float angle =
        (bendAngle + waveAngle) * boneWeight;

    const float maxAngle =
        FMath::Clamp(
            channel.MaxAngle,
            0.0f,
            180.0f);

    return FMath::Clamp(
        angle,
        -maxAngle,
        maxAngle);
}

//////////////////////////////////////////////////////////////////////////
// Evaluate Chain

void FKMAnimNode_SpineWave::EvaluateChain(
    const FKMSpineWaveChain& chain,
    const FKMSpineWaveChainRuntime& runtime,
    FComponentSpacePoseContext& output,
    TArray<FBoneTransform>& outBoneTransforms) const
{
    if (!runtime.Valid)
    {
        return;
    }

    const int32 numBones =
        runtime.BoneIndices.Num();

    if (numBones == 0)
    {
        return;
    }

    const float chainWeight =
        FMath::Clamp(chain.Weight, 0.0f, 1.0f);

    if (FMath::IsNearlyZero(chainWeight))
    {
        return;
    }

    const FBoneContainer& boneContainer =
        output.Pose.GetPose().GetBoneContainer();

    const FRichCurve* amplitudeCurve =
        chain.AmplitudeCurve.GetRichCurveConst();

    const bool bHasAmplitudeCurve =
        amplitudeCurve != nullptr &&
        amplitudeCurve->GetNumKeys() > 0;

    FTransform modifiedParentTransform =
        FTransform::Identity;

    for (int32 index = 0; index < numBones; ++index)
    {
        const FCompactPoseBoneIndex boneIndex =
            runtime.BoneIndices[index];

        const FCompactPoseBoneIndex parentIndex =
            boneContainer.GetParentBoneIndex(boneIndex);

        // Read the original component-space pose.
        const FTransform inputTransform =
            output.Pose.GetComponentSpaceTransform(
                boneIndex);

        FTransform inputParentTransform =
            FTransform::Identity;

        if (parentIndex.GetInt() != INDEX_NONE)
        {
            inputParentTransform =
                output.Pose.GetComponentSpaceTransform(
                    parentIndex);
        }

        // Preserve the original local translation,
        // rotation and scale.
        FTransform localTransform =
            inputTransform.GetRelativeTransform(
                inputParentTransform);

        if (index == 0)
        {
            modifiedParentTransform =
                inputParentTransform;
        }

        const bool bShouldApplyWave =
            index > 0 || chain.AffectStartBone;

        if (bShouldApplyWave)
        {
            const float normalizedDistance =
                runtime.NormalizedDistances[index];

            float curveWeight = 1.0f;

            if (bHasAmplitudeCurve)
            {
                curveWeight =
                    FMath::Max(
                        0.0f,
                        amplitudeCurve->Eval(
                            normalizedDistance));
            }

            const float boneWeight =
                chainWeight * curveWeight;

            // Reverse only the spatial wave direction.
            const float bonePhase =
                chain.ReverseWave
                    ? -static_cast<float>(index)
                    : static_cast<float>(index);

            const float angleX =
                EvaluateWaveChannel(
                    chain.WaveX,
                    runtime.WaveX,
                    bonePhase,
                    boneWeight);

            const float angleY =
                EvaluateWaveChannel(
                    chain.WaveY,
                    runtime.WaveY,
                    bonePhase,
                    boneWeight);

            const float angleZ =
                EvaluateWaveChannel(
                    chain.WaveZ,
                    runtime.WaveZ,
                    bonePhase,
                    boneWeight);

            const FQuat rotationX(
                FVector::ForwardVector,
                FMath::DegreesToRadians(angleX));

            const FQuat rotationY(
                FVector::RightVector,
                FMath::DegreesToRadians(angleY));

            const FQuat rotationZ(
                FVector::UpVector,
                FMath::DegreesToRadians(angleZ));

            // Fixed local-axis rotation order.
            const FQuat waveRotation =
                rotationZ *
                rotationY *
                rotationX;

            const FQuat resultRotation =
                (
                    localTransform.GetRotation() *
                    waveRotation
                ).GetNormalized();

            localTransform.SetRotation(resultRotation);
        }

        // Rebuild component-space pose using the
        // already modified parent transform.
        FTransform resultTransform =
            localTransform * modifiedParentTransform;

        resultTransform.NormalizeRotation();

        outBoneTransforms.Add(
            FBoneTransform(
                boneIndex,
                resultTransform));

        // Pass the modified transform to the next bone.
        modifiedParentTransform = resultTransform;
    }
}

//////////////////////////////////////////////////////////////////////////
// Evaluate Skeletal Control

void FKMAnimNode_SpineWave::EvaluateSkeletalControl_AnyThread(
    FComponentSpacePoseContext& output,
    TArray<FBoneTransform>& outBoneTransforms)
{
    check(outBoneTransforms.Num() == 0);

    if (RuntimeChains.Num() != Chains.Num())
    {
        return;
    }

    for (int32 chainIndex = 0;
        chainIndex < Chains.Num();
        ++chainIndex)
    {
        const FKMSpineWaveChain& chain =
            Chains[chainIndex];

        const FKMSpineWaveChainRuntime& runtime =
            RuntimeChains[chainIndex];

        EvaluateChain(
            chain,
            runtime,
            output,
            outBoneTransforms);
    }

    // SkeletalControlBase requires sorted bone transforms.
    outBoneTransforms.Sort(
        [](const FBoneTransform& a,
           const FBoneTransform& b)
        {
            return a.BoneIndex.GetInt() <
                   b.BoneIndex.GetInt();
        });

#if ENABLE_ANIM_DEBUG

    if (DrawDebug && output.AnimInstanceProxy)
    {
        const FTransform& componentToWorld =
            output.AnimInstanceProxy->GetComponentTransform();

        for (const FKMSpineWaveChainRuntime& runtime :
            RuntimeChains)
        {
            if (!runtime.Valid)
            {
                continue;
            }

            FVector previousPosition =
                FVector::ZeroVector;

            bool bHasPreviousPosition = false;

            for (const FCompactPoseBoneIndex& boneIndex :
                runtime.BoneIndices)
            {
                const FBoneTransform* result =
                    outBoneTransforms.FindByPredicate(
                        [&boneIndex](
                            const FBoneTransform& transform)
                        {
                            return transform.BoneIndex ==
                                   boneIndex;
                        });

                if (!result)
                {
                    continue;
                }

                const FVector worldPosition =
                    componentToWorld.TransformPosition(
                        result->Transform.GetLocation());

                if (bHasPreviousPosition)
                {
                    output.AnimInstanceProxy
                        ->AnimDrawDebugLine(
                            previousPosition,
                            worldPosition,
                            FColor::Green,
                            false,
                            -1.0f,
                            2.0f);
                }

                previousPosition = worldPosition;
                bHasPreviousPosition = true;
            }
        }
    }

#endif
}

//////////////////////////////////////////////////////////////////////////
// Debug Data

void FKMAnimNode_SpineWave::GatherDebugData(
    FNodeDebugData& debugData)
{
    FString debugLine =
        debugData.GetNodeName(this);

    int32 validChainCount = 0;
    int32 totalBoneCount = 0;

    for (const FKMSpineWaveChainRuntime& runtime :
        RuntimeChains)
    {
        if (runtime.Valid)
        {
            ++validChainCount;

            totalBoneCount +=
                runtime.BoneIndices.Num();
        }
    }

    debugLine += FString::Printf(
        TEXT(" (Chains: %d/%d, Bones: %d, Time: %.2f)"),
        validChainCount,
        Chains.Num(),
        totalBoneCount,
        AccumulatedTime);

    debugData.AddDebugItem(debugLine);

    ComponentPose.GatherDebugData(debugData);
}
