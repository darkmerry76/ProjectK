#pragma once

#include "CoreMinimal.h"
#include "Engine/EngineTypes.h"
#include "KMPawnMoverComponent.h"
#include "KMSegmentMoverComponent.generated.h"

USTRUCT(BlueprintType)
struct FKMSegmentPathPoint
{
    GENERATED_BODY()

    UPROPERTY(BlueprintReadOnly, Category = "Segment|Path")
    FVector Position = FVector::ZeroVector;

    UPROPERTY(BlueprintReadOnly, Category = "Segment|Path")
    FVector Normal = FVector::UpVector;
};

UCLASS(ClassGroup = (Movement), meta = (BlueprintSpawnableComponent))
class KMGAME_API UKMSegmentMoverComponent : public UKMPawnMoverComponent
{
    GENERATED_BODY()

public:

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Segment|Steering",
        meta = (ClampMin = "0.0"))
    float TurnSpeed = 90.0f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Segment|Steering",
        meta = (ClampMin = "0.0"))
    float ArrivalDistance = 30.0f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Segment|Steering",
        meta = (ClampMin = "0.0", ClampMax = "1.0"))
    float MoveInputScale = 1.0f;

    // Head-driven movement. Distances are in world centimeters.
    UPROPERTY(EditAnywhere, Category = "Segment|Head Path")
    FName HeadBoneName = TEXT("head");

    // Optional anatomical heading reference when the head is above the actor origin.
    UPROPERTY(EditAnywhere, Category = "Segment|Head Path")
    FName NeckBoneName = TEXT("neck");

    UPROPERTY(EditAnywhere, Category = "Segment|Head Path", meta = (ClampMin = "0.0"))
    float HeadToRootDistance = 0.0f;

    UPROPERTY(EditAnywhere, Category = "Segment|Head Path", meta = (ClampMin = "1.0"))
    float HeadMoveSpeed = 300.0f;

    UPROPERTY(EditAnywhere, Category = "Segment|Head Path", meta = (ClampMin = "1.0"))
    float MaxRootLag = 100.0f;

    UPROPERTY(EditAnywhere, Category = "Segment|Head Path", meta = (ClampMin = "1.0"))
    float RootFullInputDistance = 40.0f;

    UPROPERTY(EditAnywhere, Category = "Segment|Head Path", meta = (ClampMin = "1.0"))
    float PathSampleDistance = 5.0f;

    UPROPERTY(EditAnywhere, Category = "Segment|Head Path", meta = (ClampMin = "32"))
    int32 MaxPathPoints = 2048;

    UPROPERTY(EditAnywhere, Category = "Segment|Head Path", meta = (ClampMin = "1.0"))
    float TeleportResetDistance = 500.0f;

    // Record new world heights without translating the historical trail.
    UPROPERTY(EditAnywhere, Category = "Segment|Head Path")
    bool PreserveWorldPathHeight = true;

    // Visual trail only. The movement capsule and actor transform are not changed.
    UPROPERTY(EditAnywhere, Category = "Segment|Vertical Smoothing")
    bool EnableVisualHeightSmoothing = true;

    UPROPERTY(EditAnywhere, Category = "Segment|Vertical Smoothing", meta = (ClampMin = "0.001"))
    float RiseSmoothTime = 0.18f;

    UPROPERTY(EditAnywhere, Category = "Segment|Vertical Smoothing", meta = (ClampMin = "0.0"))
    float FallSmoothTime = 0.05f;

    UPROPERTY(EditAnywhere, Category = "Segment|Vertical Smoothing", meta = (ClampMin = "1.0"))
    float MaxVisualRiseSpeed = 400.0f;

    UPROPERTY(EditAnywhere, Category = "Segment|Vertical Smoothing", meta = (ClampMin = "1.0"))
    float MaxVisualFallSpeed = 600.0f;

    UPROPERTY(EditAnywhere, Category = "Segment|Vertical Smoothing", meta = (ClampMin = "1.0"))
    float MaxHeightAcceleration = 1200.0f;

    UPROPERTY(EditAnywhere, Category = "Segment|Vertical Smoothing")
    bool LogVerticalDebug = false;

    // Optional terrain sampling at the virtual head (useful for nonzero head lead).
    UPROPERTY(EditAnywhere, Category = "Segment|Head Path")
    bool TraceHeadGround = false;

    UPROPERTY(EditAnywhere, Category = "Segment|Head Path", meta = (ClampMin = "1.0"))
    float GroundTraceUp = 100.0f;

    UPROPERTY(EditAnywhere, Category = "Segment|Head Path", meta = (ClampMin = "1.0"))
    float GroundTraceDown = 300.0f;

    UPROPERTY(EditAnywhere, Category = "Segment|Head Path")
    TEnumAsByte<ECollisionChannel> GroundTraceChannel = ECC_Visibility;

    UPROPERTY(EditAnywhere, Category = "Segment|Head Path", meta = (ClampMin = "0.0"))
    float InitialHistoryLength = 2000.0f;

    UPROPERTY(EditAnywhere, Category = "Segment|Head Path")
    bool DrawPathDebug = true;

    UPROPERTY(EditAnywhere, Category = "Segment|Debug")
    bool LogMovementDebug = true;

    UPROPERTY(EditAnywhere, Category = "Segment|Debug", meta = (ClampMin = "0.1"))
    float MovementDebugInterval = 0.5f;

    UFUNCTION(BlueprintPure, Category = "Segment|Head Path")
    FVector GetHeadWorldPosition() const
    {
        return HeadWorldPosition;
    }

    UFUNCTION(BlueprintPure, Category = "Segment|Head Path")
    FVector GetHeadWorldDirection() const
    {
        return CurrentDirection;
    }

    UFUNCTION(BlueprintPure, Category = "Segment|Head Path")
    FVector GetRootPathTarget() const
    {
        return RootPathTarget;
    }

    UFUNCTION(BlueprintPure, Category = "Segment|Head Path")
    bool HasHeadPath() const
    {
        return PathInitialized;
    }

    // Game-thread snapshot; do not read this array from an animation worker thread.
    UFUNCTION(BlueprintCallable, Category = "Segment|Head Path")
    TArray<FKMSegmentPathPoint> GetHeadPathHistory() const;

    UFUNCTION(BlueprintCallable, Category = "Segment|Head Path")
    void ResetHeadPath();

    // Automatic PIE movement test. Disable for normal gameplay.
    UPROPERTY(EditAnywhere, Category = "Segment|AutoTest")
    bool AutoTestOnBeginPlay = true;

    UPROPERTY(EditAnywhere, Category = "Segment|AutoTest",
        meta = (ClampMin = "0.1"))
    float TestDirectionInterval = 2.0f;

    UPROPERTY(EditAnywhere, Category = "Segment|AutoTest")
    float TestTurnAngle = 90.0f;

    UFUNCTION(BlueprintCallable, Category = "Segment|AutoTest")
    void StartAutoTest();

    UFUNCTION(BlueprintCallable, Category = "Segment|AutoTest")
    void StopAutoTest();

    // PIE-only automatic player pursuit. StartPlayerChase can also be called explicitly.
    UPROPERTY(EditAnywhere, Category = "Segment|Player Chase")
    bool AutoChasePlayer = true;

    UPROPERTY(EditAnywhere, Category = "Segment|Player Chase", meta = (ClampMin = "0"))
    int32 ChasePlayerIndex = 0;

    UPROPERTY(EditAnywhere, Category = "Segment|Player Chase", meta = (ClampMin = "0.0"))
    float StopDistance = 100.0f;

    UPROPERTY(EditAnywhere, Category = "Segment|Player Chase", meta = (ClampMin = "0.0"))
    float ResumeDistance = 250.0f;

    UPROPERTY(EditAnywhere, Category = "Segment|Player Chase", meta = (ClampMin = "0.0"))
    float ResumeDelay = 1.0f;

    UPROPERTY(EditAnywhere, Category = "Segment|Player Chase")
    bool DrawChaseDebug = false;

    UFUNCTION(BlueprintCallable, Category = "Segment|Player Chase")
    void StartPlayerChase();

    UFUNCTION(BlueprintCallable, Category = "Segment|Player Chase")
    void StopPlayerChase();

    UFUNCTION(BlueprintCallable, Category = "Segment|Movement")
    void MoveToLocation(const FVector& targetLocation);

    UFUNCTION(BlueprintCallable, Category = "Segment|Movement")
    void MoveToDirection(const FVector& targetDirection);

    UFUNCTION(BlueprintCallable, Category = "Segment|Movement")
    void StopSegmentMovement();

    UFUNCTION(BlueprintCallable, Category = "Segment|Movement")
    void ReleaseSegmentInput();

    UFUNCTION(BlueprintPure, Category = "Segment|Movement")
    FVector GetSegmentMoveDirection() const;

    UFUNCTION(BlueprintPure, Category = "Segment|Movement")
    FVector GetSegmentSurfaceNormal() const;

    // True only while the registered surface mode is actually active;
    // existing Walking/Falling behavior remains unchanged.
    UFUNCTION(BlueprintPure, Category = "Segment|Surface")
    bool IsSurfaceMovementActive() const;

    // A separate trail of the COMMITTED movement primitive center and
    // support normal. It is not the legacy predicted head path.
    UFUNCTION(BlueprintCallable, Category = "Segment|Surface")
    TArray<FKMSegmentPathPoint> GetSurfacePathHistory() const;

    UPROPERTY(EditAnywhere, Category = "Segment|Surface")
    bool DrawSurfacePathDebug = false;

    virtual FVector ConsumeInputVector() const override;

protected:

    virtual void BeginPlay() override;

    virtual void TickComponent(float deltaTime, ELevelTick tickType,
        FActorComponentTickFunction* thisTickFunction) override;

private:

    enum class EInputMode : uint8
    {
        Inherited,
        Stopped,
        Direction,
        Location
    };

    EInputMode InputMode = EInputMode::Inherited;
    FVector TargetLocation = FVector::ZeroVector;
    FVector TargetDirection = FVector::ZeroVector;
    FVector CurrentDirection = FVector::ZeroVector;
    FVector CachedInput = FVector::ZeroVector;

    bool AutoTestActive = false;
    double TestElapsedTime = 0.0;
    FVector TestDirection = FVector::ForwardVector;

    enum class EChaseState : uint8
    {
        Chase,
        Idle,
        Wait
    };

    bool PlayerChaseActive = false;
    EChaseState ChaseState = EChaseState::Chase;
    double ChaseWaitElapsed = 0.0;

    void UpdatePlayerChase(float deltaTime);
    void PauseChaseMovement();

    TArray<FKMSegmentPathPoint> HeadPathHistory;
    TArray<FKMSegmentPathPoint> SurfacePathHistory;
    FKMSegmentPathPoint SurfacePathLivePoint;
    bool bHasSurfacePathPoint = false;
    bool bWasSurfaceMovementActive = false;
    void UpdateSurfaceSteering(float deltaTime);
    void RecordSurfacePath();
    void ResetSurfacePath();
    FVector GetSurfaceRootPosition() const;
    FVector GetSurfaceRootForward() const;
    FVector HeadWorldPosition = FVector::ZeroVector;
    FVector RootPathTarget = FVector::ZeroVector;
    FVector PreviousActorLocation = FVector::ZeroVector;
    FVector HeadHeightOffset = FVector::ZeroVector;
    FVector LastPathSample = FVector::ZeroVector;
    double EffectiveHeadDistance = 0.0;
    bool PathInitialized = false;

    double DebugElapsed = 0.0;
    double DebugLagScale = 0.0;
    double DebugTravel = 0.0;
    mutable int32 DebugInputReads = 0;
    void LogMovementState(float deltaTime, const FVector& actorBefore);

    bool InitializeHeadPath();
    void SyncPathHeight(const FVector& actorLocation);
    FVector ResolveHeadHeight(const FVector& candidate, const FVector& actorLocation, float deltaTime);
    double VisualHeadZ = 0.0;
    double VisualHeightVelocity = 0.0;
    double RawHeadZ = 0.0;
    double LastActorDeltaZ = 0.0;
    bool TraceGround(const FVector& position, double& outHeight) const;
    double ActorGroundClearance = 0.0;
    bool HasGroundCalibration = false;
    void AppendHeadPath(const FVector& position);
    FVector SampleHeadPath(double distance) const;
    void DrawHeadPath() const;
    void UpdateAutoTest(float deltaTime);
    void SetDirectionInput(const FVector& targetDirection);
    void UpdateSteering(float deltaTime);
    void InitializeDirection();
};
