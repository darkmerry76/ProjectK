#include "KMAnimGraphNode_SpineFollow.h"

#include "Animation/Skeleton.h"
#include "ReferenceSkeleton.h"
#include "Kismet2/CompilerResultsLog.h"

#define LOCTEXT_NAMESPACE "KMAnimGraphNode_SpineFollow"

FText UKMAnimGraphNode_SpineFollow::GetNodeTitle(ENodeTitleType::Type titleType) const
{
    return LOCTEXT("NodeTitle", "KM Spine Follow");
}

FText UKMAnimGraphNode_SpineFollow::GetTooltipText() const
{
    return LOCTEXT("NodeTooltip", "Follows world-space movement history using independent bone chains and length-preserving FK.");
}

FString UKMAnimGraphNode_SpineFollow::GetNodeCategory() const
{
    return TEXT("KM Animation");
}

FLinearColor UKMAnimGraphNode_SpineFollow::GetNodeTitleColor() const
{
    return FLinearColor(0.15f, 0.35f, 0.55f, 1.0f);
}

FText UKMAnimGraphNode_SpineFollow::GetControllerDescription() const
{
    return LOCTEXT("ControllerDescription", "KM Spine Follow");
}

void UKMAnimGraphNode_SpineFollow::ValidateAnimNodeDuringCompilation(
    USkeleton* forSkeleton,
    FCompilerResultsLog& messageLog)
{
    Super::ValidateAnimNodeDuringCompilation(forSkeleton, messageLog);

    if (!forSkeleton)
    {
        return;
    }

    if (Node.Chains.IsEmpty())
    {
        messageLog.Warning(TEXT("@@ has no spine follow chains."), this);
        return;
    }

    const FReferenceSkeleton& referenceSkeleton = forSkeleton->GetReferenceSkeleton();
    TSet<int32> usedBones;
    TSet<int32> parentBones;

    for (int32 chainIndex = 0; chainIndex < Node.Chains.Num(); ++chainIndex)
    {
        const FKMSpineFollowChain& chain = Node.Chains[chainIndex];
        const FString chainName = chain.ChainName.IsNone()
            ? FString::Printf(TEXT("Chain[%d]"), chainIndex)
            : chain.ChainName.ToString();

        const int32 startIndex = referenceSkeleton.FindBoneIndex(chain.StartBone.BoneName);
        const int32 endIndex = referenceSkeleton.FindBoneIndex(chain.EndBone.BoneName);

        if (startIndex == INDEX_NONE || endIndex == INDEX_NONE)
        {
            messageLog.Warning(*FString::Printf(TEXT("@@ : %s has an invalid or missing Start Bone or End Bone."), *chainName), this);
            continue;
        }

        TArray<int32> chainBones;
        int32 currentIndex = endIndex;

        while (currentIndex != INDEX_NONE)
        {
            chainBones.Add(currentIndex);

            if (currentIndex == startIndex)
            {
                break;
            }

            currentIndex = referenceSkeleton.GetParentIndex(currentIndex);
        }

        if (currentIndex != startIndex || chainBones.Num() < 2)
        {
            messageLog.Warning(*FString::Printf(TEXT("@@ : %s requires at least two bones, with Start Bone an ancestor of End Bone."), *chainName), this);
            continue;
        }

        const FName sourceName = !chain.PathSourceBone.BoneName.IsNone()
            ? chain.PathSourceBone.BoneName
            : Node.PathSourceBone.BoneName;
        const int32 sourceIndex = sourceName.IsNone()
            ? startIndex
            : referenceSkeleton.FindBoneIndex(sourceName);

        if (sourceIndex == INDEX_NONE)
        {
            messageLog.Warning(*FString::Printf(TEXT("@@ : %s has an invalid Path Source Bone."), *chainName), this);
            continue;
        }

        if (sourceIndex != startIndex && chainBones.Contains(sourceIndex))
        {
            messageLog.Warning(*FString::Printf(TEXT("@@ : %s cannot use a controlled descendant as its Path Source Bone."), *chainName), this);
            continue;
        }

        bool conflict = false;

        for (const int32 boneIndex : chainBones)
        {
            if (usedBones.Contains(boneIndex) || parentBones.Contains(boneIndex))
            {
                conflict = true;
                break;
            }
        }

        TArray<int32> ancestors;
        int32 parentIndex = referenceSkeleton.GetParentIndex(startIndex);

        while (parentIndex != INDEX_NONE)
        {
            if (usedBones.Contains(parentIndex))
            {
                conflict = true;
                break;
            }

            ancestors.Add(parentIndex);
            parentIndex = referenceSkeleton.GetParentIndex(parentIndex);
        }

        if (conflict)
        {
            messageLog.Warning(*FString::Printf(TEXT("@@ : %s overlaps or depends on another chain; this chain will be skipped."), *chainName), this);
            continue;
        }

        for (const int32 boneIndex : chainBones)
        {
            usedBones.Add(boneIndex);
        }

        for (const int32 ancestor : ancestors)
        {
            parentBones.Add(ancestor);
        }
    }
}

#undef LOCTEXT_NAMESPACE
