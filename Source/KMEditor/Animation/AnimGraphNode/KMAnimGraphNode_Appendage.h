#pragma once

#include "CoreMinimal.h"
#include "AnimGraphNode_SkeletalControlBase.h"
#include "Animation/AnimNode/KMAnimNode_Appendage.h"
#include "KMAnimGraphNode_Appendage.generated.h"

UCLASS()
class UKMAnimGraphNode_Appendage : public UAnimGraphNode_SkeletalControlBase
{
    GENERATED_BODY()

public:
    UPROPERTY(EditAnywhere, Category = "Settings")
    FKMAnimNode_Appendage Node;

    virtual FText GetNodeTitle(ENodeTitleType::Type titleType) const override;
    virtual FText GetTooltipText() const override;
    virtual FString GetNodeCategory() const override;

protected:
    virtual FText GetControllerDescription() const override;
    virtual const FAnimNode_SkeletalControlBase* GetNode() const override { return &Node; }
};
