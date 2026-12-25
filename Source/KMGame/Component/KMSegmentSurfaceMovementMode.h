#pragma once

#include "CoreMinimal.h"
#include "Engine/EngineTypes.h"
#include "MovementMode.h"
#include "CollisionQueryParams.h"
#include "CollisionShape.h"
#include "KMSegmentSurfaceMovementMode.generated.h"

class USceneComponent;
class UPrimitiveComponent;
class UWorld;
class AActor;

struct KMGAME_API FKMSegmentCollisionQuery
{
    const UPrimitiveComponent& Primitive;
    const UWorld* World;
    FCollisionQueryParams Params;
    FCollisionResponseParams Responses;

    FKMSegmentCollisionQuery(const UPrimitiveComponent& primitive, const AActor* ignored = nullptr);
    bool TraceRaw(const FVector& from, const FVector& to, FHitResult& hit) const;
    bool SweepBlockedRaw(const FVector& from, const FVector& to, const FQuat& rotation,
        const FCollisionShape& shape, FHitResult& hit) const;
    bool CanOrientRaw(const FVector& center, const FQuat& rotation, const FCollisionShape& shape) const;
    static bool GetShape(const UPrimitiveComponent& primitive, FCollisionShape& outShape,
        double& outHalfHeight, double& outRadius);
};

enum class EKMSegmentSurfaceRouteStatus : uint8
{
    Unknown,
    Clear,
    Corner,
    Step,
    Blocked
};

UCLASS(BlueprintType, EditInlineNew, DefaultToInstanced, meta=(DisplayName="KM Segment Surface Movement"))
class KMGAME_API UKMSegmentSurfaceMovementMode : public UBaseMovementMode
{
    GENERATED_BODY()

public:
    UKMSegmentSurfaceMovementMode();

    static const FName ModeName;

    static constexpr float MaxSubstepDistance = 8.f;
    static constexpr float SurfaceSkin = 2.f;
    static constexpr float SurfaceProbeReach = 100.f;
    static const FName WalkingMovementMode;
    static constexpr float EntryLookAhead = 150.f;
    static constexpr float MinClimbAngle = 50.f;
    static constexpr float MaxStepOverHeight = 450.f;
    static constexpr float MinStepOverHeight = 6.f;
    static constexpr float SurfaceDebugInterval = 0.5f;
    static const FName UnsupportedMovementMode;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Surface|Movement", meta=(ClampMin="1.0"))
    float MaxMoveSpeed = 300.f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Surface|Movement", meta=(ClampMin="1.0"))
    float Acceleration = 1500.f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Surface|Movement", meta=(ClampMin="1.0"))
    float Deceleration = 2000.f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Surface|Contact", meta=(ClampMin="1.0", ClampMax="120.0"))
    float MaxSurfaceTurnAngle = 105.f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Surface|Debug", meta=(DisplayName="Log Surface"))
    bool bIsLoggingSurfaceTransitions = false;

    const bool& LogSurfaceEvaluation = bIsLoggingSurfaceTransitions;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Surface|Debug", meta=(DisplayName="Draw Debug"))
    bool DrawSurfaceProbeDebug = false;
    bool CanEnterFromWalking(const FSimulationTickParams& params, const TCHAR** outReason = nullptr) const;
    bool ProbeWalkingEntry(USceneComponent* updated, const FVector& direction) const;
    bool HasTravelStalled() const { return bIsTravelStalled; }
    FVector GetReleaseHeading() const { return ReleaseHeading; }

    EKMSegmentSurfaceRouteStatus ProbeTravelRoute(USceneComponent* updated, const FVector& direction,
        float lookAheadDistance) const;

    virtual void GenerateMove_Implementation(const FMoverSimContext& simContext,
        const FMoverTickStartData& startState, const FMoverTimeStep& timeStep,
        FProposedMove& outProposedMove) const override;

    virtual void SimulationTick_Implementation(const FSimulationTickParams& params,
        FMoverTickEndData& outputState) override;

private:
    double NextSurfaceDebugTime = 0.0;
    double NextStallDebugTime = 0.0;
    bool bIsTravelStalled = false;
    FVector BlockedAnchor = FVector::ZeroVector;
    double BlockedIntentDistance = 0.0;
    FVector EscapeGoal = FVector::ZeroVector;
    FVector ReleaseHeading = FVector::ZeroVector;
    bool bIsEscapingSurface = false;
};
