#pragma once

#include "KMSegmentMoverComponent.h"
#include "KMCreatureMoverComponent.generated.h"

UCLASS(ClassGroup = (Movement), meta = (BlueprintSpawnableComponent))
class KMGAME_API UKMCreatureMoverComponent : public UKMSegmentMoverComponent
{
    GENERATED_BODY()
};
