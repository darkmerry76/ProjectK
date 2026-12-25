#include "KMAnimGraphNode_SegmentLeg.h"

#define LOCTEXT_NAMESPACE "KMAnimGraphNode_SegmentLeg"

FText UKMAnimGraphNode_SegmentLeg::GetNodeTitle(ENodeTitleType::Type TitleType) const
{
    return GetControllerDescription();
}

FText UKMAnimGraphNode_SegmentLeg::GetTooltipText() const
{
    return LOCTEXT("Tooltip", "Procedural segment leg posture and inner-turn folding. Evaluate after SpineFollow.");
}

FText UKMAnimGraphNode_SegmentLeg::GetControllerDescription() const
{
    return LOCTEXT("Title", "KM Segment Leg");
}

#undef LOCTEXT_NAMESPACE
