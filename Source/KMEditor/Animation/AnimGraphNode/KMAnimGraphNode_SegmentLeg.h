#pragma once

#include "CoreMinimal.h"
#include "AnimGraphNode_SkeletalControlBase.h"
#include "Animation/AnimNode/KMAnimNode_SegmentLeg.h"
#include "KMAnimGraphNode_SegmentLeg.generated.h"

// Place in the same editor module as the existing SpineFollow graph node.
UCLASS()
class UKMAnimGraphNode_SegmentLeg : public UAnimGraphNode_SkeletalControlBase
{
    GENERATED_BODY()
public:
    UPROPERTY(EditAnywhere, Category="Settings")
    FKMAnimNode_SegmentLeg Node;

    virtual FText GetNodeTitle(ENodeTitleType::Type TitleType) const override;
    virtual FText GetTooltipText() const override;
    virtual FText GetControllerDescription() const override;
protected:
    virtual const FAnimNode_SkeletalControlBase* GetNode() const override { return &Node; }
};
