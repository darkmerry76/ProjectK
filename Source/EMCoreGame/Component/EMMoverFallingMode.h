#pragma once

#include "CoreMinimal.h"
#include "DefaultMovementSet/Modes/FallingMode.h"
#include "EMMoverFallingMode.generated.h"

UCLASS(BlueprintType, EditInlineNew, DefaultToInstanced, meta=(DisplayName="EM Mover Falling"))
class EMCOREGAME_API UEMMoverFallingMode : public UFallingMode
{
    GENERATED_BODY()

public:
    UEMMoverFallingMode(const FObjectInitializer& objectInitializer);

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Falling|Debug")
    bool bIsLoggingRecovery = false;

    virtual void GenerateMove_Implementation(const FMoverSimContext& simContext,
        const FMoverTickStartData& startState, const FMoverTimeStep& timeStep,
        FProposedMove& outProposedMove) const override;

    virtual void SimulationTick_Implementation(const FSimulationTickParams& params,
        FMoverTickEndData& outputState) override;

protected:
    virtual bool TryHandleBlockedContact(const FSimulationTickParams& params, FMoverTickEndData& outputState,
        const FHitResult& contact, const FVector& gravityDown);

private:
    FVector RecoveryGoal = FVector::ZeroVector;
    FVector RecoveryExitGoal = FVector::ZeroVector;
    FVector RecoveryLastPosition = FVector::ZeroVector;
    bool bIsRecovering = false;
    mutable double NextGenerateTraceTime = 0.0;
    double NextSimulationTraceTime = 0.0;

    void StepRecovery(const FSimulationTickParams& params, FMoverTickEndData& outputState,
        const FVector& gravityDown, double maxStep, double deltaTime, bool bTrace);

    void LogRecovery(bool bTrace, const TCHAR* reason, const FSimulationTickParams& params,
        const FVector& initialPosition, const FHitResult& contact, const FVector& goal, int32 penetrationCount);
};
