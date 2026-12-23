#pragma once

#include "CoreMinimal.h"
#include "MovementModeTransition.h"
#include "KMSegmentSurfaceTransition.generated.h"

/**
 * Register under Walking > Mover > Transitions.
 * The Mover evaluates the transition in its synchronous simulation, before
 * handing movement to SegmentSurface. This class never moves the actor.
 */
UCLASS(BlueprintType, EditInlineNew, DefaultToInstanced,
    meta=(DisplayName="KM Segment Surface Transition"))
class KMGAME_API UKMSegmentSurfaceTransition : public UBaseMovementModeTransition
{
    GENERATED_BODY()

public:
    UKMSegmentSurfaceTransition();

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Surface|Transition")
    FName SurfaceMovementMode = TEXT("SegmentSurface");

    // Reports evaluation even if the target mode cannot be resolved.
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Surface|Debug")
    bool LogTransitionEvaluation = false;

protected:
    virtual FTransitionEvalResult Evaluate_Implementation(const FSimulationTickParams& params) const override;
    virtual void Trigger_Implementation(const FSimulationTickParams& params) override;

private:
    mutable double NextEvaluationLogTime = 0.0;
};
