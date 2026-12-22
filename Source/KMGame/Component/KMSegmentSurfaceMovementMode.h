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

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Surface|Contact")
    TEnumAsByte<ECollisionChannel> SurfaceTraceChannel = ECC_Visibility;

    // Static-world obstacle traversal is the supported V4.02 use case.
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
};
