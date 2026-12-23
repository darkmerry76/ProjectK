#include "Component/KMSegmentSurfaceTransition.h"
#include "Component/KMSegmentSurfaceMovementMode.h"

#include "MoverComponent.h"
#include "MoverSimulationTypes.h"
#include "Components/SceneComponent.h"
#include "HAL/PlatformTime.h"

UKMSegmentSurfaceTransition::UKMSegmentSurfaceTransition()
{
    bSupportsAsync = false;
    bAllowModeReentry = false;
    bFirstSubStepOnly = false;
}

FTransitionEvalResult UKMSegmentSurfaceTransition::Evaluate_Implementation(const FSimulationTickParams& params) const
{
    if (IsInGameThread()==false)
    {
        return FTransitionEvalResult::NoTransition;
    }

    const auto Report = [&](const TCHAR* reason, bool bAccepted, bool bModeLogging)
    {
        if (LogTransitionEvaluation==false && bModeLogging==false) return;
        const double now=FPlatformTime::Seconds();
        if (now<NextEvaluationLogTime && bAccepted==false) return;
        NextEvaluationLogTime=now+0.5;
        const USceneComponent* updated=params.MovingComps.UpdatedComponent.Get();
        UE_LOG(LogTemp,Log,TEXT("[SegmentSurface][Evaluate] %s | Mode=%s Target=%s Updated=%s"),
            reason,*params.StartState.SyncState.MovementMode.ToString(),
            *SurfaceMovementMode.ToString(),*GetNameSafe(updated));
    };

    if (SurfaceMovementMode.IsNone())
    {
        Report(TEXT("NoTargetModeName"),false,false);
        return FTransitionEvalResult::NoTransition;
    }

    const UMoverComponent* mover=GetTypedOuter<UMoverComponent>();
    if (mover==nullptr)
    {
        Report(TEXT("MissingOwningMover"),false,false);
        return FTransitionEvalResult::NoTransition;
    }
    const UKMSegmentSurfaceMovementMode* surfaceMode =
        mover->FindMode_Mutable<UKMSegmentSurfaceMovementMode>(SurfaceMovementMode,false);
    if (surfaceMode==nullptr)
    {
        Report(TEXT("TargetModeNotRegistered"),false,false);
        return FTransitionEvalResult::NoTransition;
    }
    if (params.StartState.SyncState.MovementMode!=surfaceMode->WalkingMovementMode
        || params.StartState.SyncState.MovementMode==SurfaceMovementMode)
    {
        Report(TEXT("NotWalking"),false,surfaceMode->LogSurfaceEvaluation);
        return FTransitionEvalResult::NoTransition;
    }

    const TCHAR* reason=TEXT("Rejected");
    const bool bAccepted=surfaceMode->CanEnterFromWalking(params,&reason);
    Report(reason,bAccepted,surfaceMode->LogSurfaceEvaluation);
    return bAccepted ? FTransitionEvalResult(SurfaceMovementMode) : FTransitionEvalResult::NoTransition;
}

void UKMSegmentSurfaceTransition::Trigger_Implementation(const FSimulationTickParams& params)
{
    const UMoverComponent* mover = GetTypedOuter<UMoverComponent>();
    const UKMSegmentSurfaceMovementMode* surfaceMode = mover!=nullptr
        ? mover->FindMode_Mutable<UKMSegmentSurfaceMovementMode>(SurfaceMovementMode,false)
        : nullptr;
    if (surfaceMode!=nullptr && surfaceMode->bIsLoggingSurfaceTransitions==true)
    {
        const USceneComponent* updated=params.MovingComps.UpdatedComponent.Get();
        UE_LOG(LogTemp,Log,TEXT("[SegmentSurface] Enter %s -> %s | Updated=%s"),
            *params.StartState.SyncState.MovementMode.ToString(),
            *SurfaceMovementMode.ToString(),*GetNameSafe(updated));
    }
}
