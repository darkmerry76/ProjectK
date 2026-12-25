#include "EMMoverStandaloneLiaisonComponent.h"

DEFINE_LOG_CATEGORY_STATIC(LogEMMoverLiaison, Log, All);

void UEMMoverStandaloneLiaisonComponent::InitializeComponent()
{
    const UWorld* world = GetWorld();

    if (!world || !world->IsGameWorld())
    {
        UActorComponent::InitializeComponent();

        UE_LOG(LogEMMoverLiaison, Log,
            TEXT("Skip Simulation Initialize: %s"),
            *GetPathName());

        return;
    }

    Super::InitializeComponent();
}

void UEMMoverStandaloneLiaisonComponent::EndPlay(const EEndPlayReason::Type endPlayReason)
{
    UE_LOG(LogEMMoverLiaison, Log, TEXT("EndPlay: %s Reason=%d"),
        *GetPathName(), static_cast<int32>(endPlayReason));

    Super::EndPlay(endPlayReason);
}

void UEMMoverStandaloneLiaisonComponent::UninitializeComponent()
{
    UE_LOG(LogEMMoverLiaison, Log, TEXT("Uninitialize begin: %s"), *GetPathName());

    Super::UninitializeComponent();

    UE_LOG(LogEMMoverLiaison, Log, TEXT("Uninitialize end: %s"), *GetPathName());
}
