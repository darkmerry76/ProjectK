
#pragma once

#include "CoreMinimal.h"
#include "AnimGraphNode_SkeletalControlBase.h"
#include "Animation/AnimNode/KMAnimNode_SpineWave.h"
#include "KMAnimGraphNode_SpineWave.generated.h"

UCLASS()
class KMEDITOR_API UKMAnimGraphNode_SpineWave
    : public UAnimGraphNode_SkeletalControlBase
{
    GENERATED_BODY()

public:

    UPROPERTY(EditAnywhere, Category = "Settings")
    FKMAnimNode_SpineWave Node;

public:

    virtual FText GetNodeTitle(
        ENodeTitleType::Type titleType) const override;

    virtual FText GetTooltipText() const override;

    virtual FString GetNodeCategory() const override;

    virtual FLinearColor GetNodeTitleColor() const override;

    virtual FText GetControllerDescription() const override;

    virtual void ValidateAnimNodeDuringCompilation(
        USkeleton* forSkeleton,
        FCompilerResultsLog& messageLog) override;

protected:

    virtual const FAnimNode_SkeletalControlBase* GetNode()
        const override
    {
        return &Node;
    }
};
