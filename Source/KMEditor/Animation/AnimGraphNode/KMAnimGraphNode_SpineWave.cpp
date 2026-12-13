
#include "KMAnimGraphNode_SpineWave.h"
#include "Animation/Skeleton.h"
#include "Kismet2/CompilerResultsLog.h"

#define LOCTEXT_NAMESPACE "KMAnimGraphNode_SpineWave"

//////////////////////////////////////////////////////////////////////////
// Node Title

FText UKMAnimGraphNode_SpineWave::GetNodeTitle(
    ENodeTitleType::Type titleType) const
{
    return LOCTEXT(
        "NodeTitle",
        "KM Spine Wave");
}

//////////////////////////////////////////////////////////////////////////
// Tooltip

FText UKMAnimGraphNode_SpineWave::GetTooltipText() const
{
    return LOCTEXT(
        "NodeTooltip",
        "Applies procedural rotation waves to multiple "
        "bone chains while preserving local bone lengths.");
}

//////////////////////////////////////////////////////////////////////////
// Category

FString UKMAnimGraphNode_SpineWave::GetNodeCategory() const
{
    return TEXT("KM Animation");
}

//////////////////////////////////////////////////////////////////////////
// Title Color

FLinearColor UKMAnimGraphNode_SpineWave::GetNodeTitleColor() const
{
    return FLinearColor(
        0.15f,
        0.45f,
        0.35f,
        1.0f);
}

//////////////////////////////////////////////////////////////////////////
// Controller Description

FText UKMAnimGraphNode_SpineWave::GetControllerDescription() const
{
    return LOCTEXT(
        "ControllerDescription",
        "KM Spine Wave");
}

//////////////////////////////////////////////////////////////////////////
// Validation

void UKMAnimGraphNode_SpineWave::ValidateAnimNodeDuringCompilation(
    USkeleton* forSkeleton,
    FCompilerResultsLog& messageLog)
{
    Super::ValidateAnimNodeDuringCompilation(
        forSkeleton,
        messageLog);

    if (!forSkeleton)
    {
        return;
    }

    if (Node.Chains.IsEmpty())
    {
        messageLog.Warning(
            TEXT("@@ has no spine wave chains."),
            this);

        return;
    }

    const FReferenceSkeleton& referenceSkeleton =
        forSkeleton->GetReferenceSkeleton();

    TSet<int32> usedBoneIndices;

    for (int32 chainIndex = 0;
        chainIndex < Node.Chains.Num();
        ++chainIndex)
    {
        const FKMSpineWaveChain& chain =
            Node.Chains[chainIndex];

        const FName startBoneName =
            chain.StartBone.BoneName;

        const FName endBoneName =
            chain.EndBone.BoneName;

        const FString chainName =
            chain.ChainName.IsNone()
                ? FString::Printf(
                    TEXT("Chain[%d]"),
                    chainIndex)
                : chain.ChainName.ToString();

        //////////////////////////////////////////////////////////////
        // Bone Name Validation

        if (startBoneName.IsNone() ||
            endBoneName.IsNone())
        {
            messageLog.Warning(
                *FString::Printf(
                    TEXT("@@ : %s has an undefined "
                         "Start Bone or End Bone."),
                    *chainName),
                this);

            continue;
        }

        const int32 startIndex =
            referenceSkeleton.FindBoneIndex(
                startBoneName);

        const int32 endIndex =
            referenceSkeleton.FindBoneIndex(
                endBoneName);

        if (startIndex == INDEX_NONE ||
            endIndex == INDEX_NONE)
        {
            messageLog.Warning(
                *FString::Printf(
                    TEXT("@@ : %s contains an invalid bone."),
                    *chainName),
                this);

            continue;
        }

        //////////////////////////////////////////////////////////////
        // Chain Hierarchy Validation

        TArray<int32> chainBoneIndices;

        int32 currentIndex = endIndex;

        bool foundStart = false;

        while (currentIndex != INDEX_NONE)
        {
            chainBoneIndices.Add(currentIndex);

            if (currentIndex == startIndex)
            {
                foundStart = true;
                break;
            }

            currentIndex =
                referenceSkeleton.GetParentIndex(
                    currentIndex);
        }

        if (!foundStart)
        {
            messageLog.Warning(
                *FString::Printf(
                    TEXT("@@ : %s Start Bone must be "
                         "an ancestor of End Bone."),
                    *chainName),
                this);

            continue;
        }

        //////////////////////////////////////////////////////////////
        // Overlapping Chain Validation

        bool overlapping = false;

        for (const int32 boneIndex : chainBoneIndices)
        {
            if (usedBoneIndices.Contains(boneIndex))
            {
                overlapping = true;
                break;
            }
        }

        if (overlapping)
        {
            messageLog.Warning(
                *FString::Printf(
                    TEXT("@@ : %s overlaps another chain."),
                    *chainName),
                this);

            continue;
        }

        for (const int32 boneIndex : chainBoneIndices)
        {
            usedBoneIndices.Add(boneIndex);
        }

        //////////////////////////////////////////////////////////////
        // Wave Channel Validation

        if (!chain.WaveX.Enabled &&
            !chain.WaveY.Enabled &&
            !chain.WaveZ.Enabled)
        {
            messageLog.Warning(
                *FString::Printf(
                    TEXT("@@ : %s has no enabled "
                         "wave channels."),
                    *chainName),
                this);
        }
    }
}

#undef LOCTEXT_NAMESPACE
