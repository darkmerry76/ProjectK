#include "KMAnimGraphNode_Appendage.h"

#define LOCTEXT_NAMESPACE "KMAnimGraphNode_Appendage"

FText UKMAnimGraphNode_Appendage::GetNodeTitle(ENodeTitleType::Type titleType) const
{
    return LOCTEXT("Title", "KM Appendage");
}

FText UKMAnimGraphNode_Appendage::GetControllerDescription() const
{
    return LOCTEXT("Controller", "KM Appendage");
}

FText UKMAnimGraphNode_Appendage::GetTooltipText() const
{
    return LOCTEXT("Tooltip", "Independent procedural bone chains with same-frame game-thread collision, iterative bend and length constraints.");
}

FString UKMAnimGraphNode_Appendage::GetNodeCategory() const
{
    return TEXT("KM|Skeletal Controls");
}

#undef LOCTEXT_NAMESPACE
