#pragma once

#include "CoreMinimal.h"
#include "Engine/EngineTypes.h"
#include "MovementMode.h"
#include "KMSegmentSurfaceMovementMode.generated.h"

/**
 * Synchronous, kinematic surface locomotion for the Standalone Mover backend.
 * The movement primitive is the authority. Its committed Up is the support
 * normal and its X axis is the travel tangent. No pose or virtual head moves
 * the actor, and no unswept translation is used.
 */
UCLASS(BlueprintType, EditInlineNew, DefaultToInstanced, meta=(DisplayName="KM Segment Surface Movement"))
class KMGAME_API UKMSegmentSurfaceMovementMode : public UBaseMovementMode
{
    GENERATED_BODY()

public:
    UKMSegmentSurfaceMovementMode();

    static const FName ModeName;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Surface|Movement", meta=(ClampMin="1.0"))
    float MaxMoveSpeed = 300.f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Surface|Movement", meta=(ClampMin="1.0"))
    float Acceleration = 1500.f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Surface|Movement", meta=(ClampMin="1.0"))
    float Deceleration = 2000.f;

    // Surface turns are processed in distance-limited slices, independently
    // of the display frame rate.
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Surface|Movement", meta=(ClampMin="1.0", ClampMax="50.0"))
    float MaxSubstepDistance = 8.f;

    // Additional center clearance beyond the bounding radius of the sphere
    // or capsule. It leaves room to rotate the capsule at a face boundary.
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Surface|Contact", meta=(ClampMin="0.5", ClampMax="20.0"))
    float SurfaceSkin = 2.f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Surface|Contact", meta=(ClampMin="5.0", ClampMax="300.0"))
    float SurfaceProbeReach = 45.f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Surface|Contact", meta=(ClampMin="1.0"))
    float MaxContactCorrectionSpeed = 300.f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Surface|Contact", meta=(ClampMin="1.0", ClampMax="120.0"))
    float MaxSurfaceTurnAngle = 105.f;

    // Use the same blocking responses as the actual movement primitive.
    // Visibility is only necessary when an explicit adhesion trace is desired.
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Surface|Contact")
    bool bIsUsingMovementCollision = true;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Surface|Contact",
        meta=(EditCondition="!bIsUsingMovementCollision"))
    TEnumAsByte<ECollisionChannel> SurfaceTraceChannel = ECC_Visibility;

    // Transition checks operate on the actual input and collision shape.
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Surface|Transition")
    FName WalkingMovementMode = TEXT("Walking");

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Surface|Transition",
        meta=(ClampMin="5.0", ClampMax="300.0"))
    float EntryLookAhead = 40.f;

    // Leave ordinary walkable slopes to the existing Walking mode.
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Surface|Transition",
        meta=(ClampMin="1.0", ClampMax="89.0"))
    float MinClimbAngle = 50.f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Surface|Transition",
        meta=(ClampMin="5.0", ClampMax="500.0"))
    float WalkingReturnClearance = 100.f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Surface|Transition")
    bool bIsReturningToWalking = true;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Surface|Debug")
    bool bIsLoggingSurfaceTransitions = true;

    // A short ledge can be below the capsule-center ray. Its verified
    // top is traversed upright rather than forcing an impossible wall turn.
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Surface|Transition")
    bool bIsStepOverEnabled = true;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Surface|Transition", meta=(ClampMin="1.0", ClampMax="500.0"))
    float MaxStepOverHeight = 250.f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Surface|Transition", meta=(ClampMin="0.5", ClampMax="100.0"))
    float MinStepOverHeight = 6.f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Surface|Debug")
    bool DrawSurfaceProbeDebug = false;

    // Also reports rejected transitions (throttled).
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Surface|Debug")
    bool LogSurfaceEvaluation = false;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Surface|Debug", meta=(ClampMin="0.1"))
    float SurfaceDebugInterval = 0.5f;

    // Evaluated by a Walking-local transition. No movement or simulation-state mutation.
    bool CanEnterFromWalking(const FSimulationTickParams& params, const TCHAR** outReason = nullptr) const;

    // Static-world obstacle traversal is the supported use case.
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Surface|Contact")
    bool bIsStaticSurfaceOnly = true;

    // A supported ledge without a confirmed continuation is a stop, rather
    // than a blind drop. An already unsupported actor uses the falling mode.
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Surface|Contact")
    FName UnsupportedMovementMode = TEXT("Falling");

    virtual void GenerateMove_Implementation(const FMoverSimContext& simContext,
        const FMoverTickStartData& startState, const FMoverTimeStep& timeStep,
        FProposedMove& outProposedMove) const override;

    virtual void SimulationTick_Implementation(const FSimulationTickParams& params,
        FMoverTickEndData& outputState) override;

private:
    // Non-authoritative, game-thread diagnostics only.
    double NextSurfaceDebugTime = 0.0;
};
