#pragma once

#include "CoreMinimal.h"
#include "Backends/MoverStandaloneLiaison.h"
#include "EMMoverStandaloneLiaisonComponent.generated.h"

UCLASS(ClassGroup = (Movement))
class EMCOREGAME_API UEMMoverStandaloneLiaisonComponent : public UMoverStandaloneLiaisonComponent
{
    GENERATED_BODY()

public:
    virtual void InitializeComponent() override;
    virtual void UninitializeComponent() override;
    virtual void EndPlay(const EEndPlayReason::Type endPlayReason) override;
};
