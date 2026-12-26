#pragma once

#include "CoreMinimal.h"
#include "Engine/EngineTypes.h"
#include "KMPawnMoverComponent.h"
#include "KMSegmentMoverComponent.generated.h"

class UKMSegmentMoverComponent;
class USkeletalMeshComponent;
class APawn;
class UKMSegmentSurfaceMovementMode;

USTRUCT()
struct FKMSegmentPostMovementTickFunction : public FTickFunction
{
    GENERATED_BODY()

    TWeakObjectPtr<UKMSegmentMoverComponent> Target;

    virtual void ExecuteTick(float deltaTime, ELevelTick tickType, ENamedThreads::Type currentThread,
        const FGraphEventRef& completionGraphEvent) override;
    virtual FString DiagnosticMessage() override;
};

template<>
struct TStructOpsTypeTraits<FKMSegmentPostMovementTickFunction>
    : public TStructOpsTypeTraitsBase2<FKMSegmentPostMovementTickFunction>
{
    enum { WithCopy = false };
};

USTRUCT(BlueprintType)
struct FKMSegmentPathPoint
{
    GENERATED_BODY()

    UPROPERTY(BlueprintReadOnly, Category = "Segment|Path")
    FVector Position = FVector::ZeroVector;

    UPROPERTY(BlueprintReadOnly, Category = "Segment|Path")
    FVector Normal = FVector::UpVector;
};

UENUM(BlueprintType)
enum class EKMSegmentAutoMode : uint8
{
    None,
    PlayerChase,
    Wander,
    AutoTest,
    WanderAndChase
};

UCLASS(ClassGroup = (Movement), meta = (BlueprintSpawnableComponent))
class KMGAME_API UKMSegmentMoverComponent : public UKMPawnMoverComponent
{
    GENERATED_BODY()

public:

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Segment|Movement")
    EKMSegmentAutoMode AutoModeOnBeginPlay = EKMSegmentAutoMode::PlayerChase;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Segment|Movement",
        meta = (ClampMin = "0.0"))
    float TurnSpeed = 90.0f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Segment|Movement", meta = (ClampMin = "1.0", DisplayName = "Minimum Turn Radius"))
    float BodyAvoidanceMinimumTurnRadius = 180.0f;

    UPROPERTY(EditAnywhere, Category = "Segment|Skeleton")
    FName HeadBoneName = TEXT("head");

    UPROPERTY(EditAnywhere, Category = "Segment|Skeleton")
    FName NeckBoneName = TEXT("neck");

    UPROPERTY(EditAnywhere, Category = "Segment|Skeleton")
    FName TailBoneName = NAME_None;

    UPROPERTY(EditAnywhere, Category = "Segment|Chase", meta = (ClampMin = "0.0"))
    float StopDistance = 100.0f;

    UPROPERTY(EditAnywhere, Category = "Segment|Chase", meta = (ClampMin = "0.0"))
    float ResumeDistance = 250.0f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Segment|Wander And Chase")
    FVector2D WanderDurationRange = FVector2D(5.0, 12.0);

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Segment|Wander And Chase", meta = (ClampMin = "0.1"))
    float MaxChaseDuration = 10.0f;

    UPROPERTY(EditAnywhere, Category = "Segment|Debug", meta = (DisplayName = "Draw Debug"))
    bool DrawPathDebug = false;

    UPROPERTY(EditAnywhere, Category = "Segment|Debug")
    bool bIsLoggingSurfaceHistory = false;

    UPROPERTY(EditAnywhere, Category = "Segment|Debug")
    bool LogMovementDebug = false;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Segment|Debug", meta = (DisplayName = "Log Search"))
    bool bIsLoggingTargetRoute = false;

    UFUNCTION(BlueprintPure, Category = "Segment|Head Path")
    FVector GetHeadWorldPosition() const
    {
        return HeadWorldPosition;
    }

    UFUNCTION(BlueprintPure, Category = "Segment|Head Path")
    FVector GetHeadWorldDirection() const
    {
        return HasHeadPath() ? SurfaceVisualFrame.GetAxisX() : CurrentDirection;
    }

    UFUNCTION(BlueprintPure, Category = "Segment|Head Path")
    FVector GetRootPathTarget() const
    {
        return PreviousRoot;
    }

    UFUNCTION(BlueprintPure, Category = "Segment|Head Path")
    bool HasHeadPath() const
    {
        return !HeadPathHistory.IsEmpty();
    }

    UFUNCTION(BlueprintCallable, Category = "Segment|Head Path")
    TArray<FKMSegmentPathPoint> GetHeadPathHistory() const;

    UFUNCTION(BlueprintCallable, Category = "Segment|Head Path")
    void ResetHeadPath();

    UFUNCTION(BlueprintCallable, Category = "Segment|AutoTest")
    void StartAutoTest();

    UFUNCTION(BlueprintCallable, Category = "Segment|AutoTest")
    void StopAutoTest() { StopSegmentMovement(); }

    UFUNCTION(BlueprintCallable, Category = "Segment|Wander")
    void StartWander();

    UFUNCTION(BlueprintCallable, Category = "Segment|Wander")
    void StopWander() { StopSegmentMovement(); }

    UFUNCTION(BlueprintCallable, Category = "Segment|Player Chase")
    void StartPlayerChase();

    UFUNCTION(BlueprintCallable, Category = "Segment|Player Chase")
    void StopPlayerChase() { StopSegmentMovement(); }

    UFUNCTION(BlueprintCallable, Category = "Segment|Wander And Chase")
    void StartWanderAndChase();

    UFUNCTION(BlueprintCallable, Category = "Segment|Wander And Chase")
    void StopWanderAndChase() { StopSegmentMovement(); }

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

    UFUNCTION(BlueprintPure, Category = "Segment|Surface")
    bool IsSurfaceMovementActive() const;

    UFUNCTION(BlueprintCallable, Category = "Segment|Surface")
    TArray<FKMSegmentPathPoint> GetSurfacePathHistory() const;

    UFUNCTION(BlueprintPure, Category = "Segment|Target Route")
    bool IsUsingNavigationRoute() const;

    bool ShouldKeepWalkingForNavigation() const { return IsUsingNavigationRoute(); }
    bool ShouldAllowSurfaceEntryForTarget(const FVector& heading) const;

    UFUNCTION(BlueprintPure, Category = "Segment|Target Route")
    FVector GetTargetRouteSteeringLocation() const;

    FTransform GetCapsuleSurfaceDebugTransform() const;

    uint64 GetSegmentVisualPoseFrame() const { return SegmentVisualPoseFrame; }
    uint32 GetHeadPathRevision() const { return HeadPathRevision; }

    virtual FVector ConsumeInputVector() const override;

protected:

    virtual void BeginPlay() override;
    virtual void EndPlay(const EEndPlayReason::Type endPlayReason) override;
    virtual void OnUnregister() override;

    virtual void TickComponent(float deltaTime, ELevelTick tickType,
        FActorComponentTickFunction* thisTickFunction) override;

private:
    friend struct FKMSegmentPostMovementTickFunction;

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

    EKMSegmentAutoMode TrackingMode = EKMSegmentAutoMode::None;
    bool bIsWanderAndChaseActive = false;
    double WanderAndChaseTimeRemaining = 0.0;
    bool bIsChaseIdle = false;
    bool bHasGroundedTarget = false;
    double GroundedTargetZ = 0.0;
    TWeakObjectPtr<APawn> ChasePawn;

    double TestElapsedTime = 0.0;
    double WanderDistanceRemaining = 0.0;
    TArray<FVector> WanderRejectedDirections;
    bool bIsWanderRecovering = false;

    TArray<FVector> RoutePoints;
    int32 RouteIndex = INDEX_NONE;
    FVector PlannedGoal = FVector::ZeroVector;
    double RouteQueryRemaining = 0.0;
    bool bIsRouteDirty = true;
    double DirectTime = -1.0;
    double NavigationTime = -1.0;
    FVector ProgressRoot = FVector::ZeroVector;
    double ProgressElapsed = 0.0;

    FVector SurfaceRecoveryHeading = FVector::ZeroVector;
    FVector SurfaceProbeNormal = FVector::UpVector;
    FVector SurfaceProbeIntent = FVector::ZeroVector;
    double SurfaceProbeRemaining = 0.0;
    double CornerTravelRemaining = 0.0;
    FVector LastSurfaceNormal = FVector::UpVector;
    bool bWasSurfaceMovementActive = false;
    bool bWasSurfaceTravelStalled = false;

    TArray<FKMSegmentPathPoint> HeadPathHistory;
    uint32 HeadPathRevision = 0;
    TArray<FKMSegmentPathPoint> SurfacePathHistory;
    FKMSegmentPathPoint SurfacePathLivePoint;
    FVector HeadWorldPosition = FVector::ZeroVector;
    FVector PreviousRoot = FVector::ZeroVector;
    FVector LastPathSample = FVector::ZeroVector;
    FVector HeadPathLiveNormal = FVector::UpVector;
    FQuat SurfaceVisualFrame = FQuat::Identity;
    FVector HeadLocalOffset = FVector::ZeroVector;
    double InitialHistoryLength = 2000.0;
    double PathSampleDistance = 5.0;
    int32 MaxPathPoints = 2048;

    FKMSegmentPostMovementTickFunction PostMovementTick;
    TWeakObjectPtr<USkeletalMeshComponent> SegmentVisualMesh;
    TWeakObjectPtr<UObject> ApplyStateTickOwner;
    FTickFunction* ApplyStateTick = nullptr;
    FQuat SegmentVisualWorldRotation = FQuat::Identity;
    FVector SegmentVisualWorldOffset = FVector::ZeroVector;
    FTransform SegmentVisualOriginalRelative = FTransform::Identity;
    bool bWasVisualAbsoluteRotation = false;
    bool bIsVisualFrameOwned = false;
    bool bHasAttemptedVisualTickBinding = false;
    uint64 SegmentVisualPoseFrame = 0;
    double DebugElapsed = 0.0;

    void BindSegmentVisualTick();
    void UnbindSegmentVisualTick();
    void TickSegmentVisualPose(float deltaTime);
    void UpdateSegmentVisualTransform(USkeletalMeshComponent& mesh);
    void UpdateVisualPath(float deltaTime);
    bool InitializeHeadPath();
    void UpdateSegmentDimensions(const USkeletalMeshComponent& mesh);
    void AppendHeadPath(const FVector& position, const FVector& normal);
    void PushHeadPathPoint(const FVector& position, const FVector& normal);
    void SeedHeadPath(const FVector& root, const FVector& head, const FQuat& frame);
    void RecordSurfacePath();
    void DrawHeadPath() const;
    void LogState(float deltaTime);

    FVector GetSurfaceRootPosition() const;
    FVector GetSurfaceRootForward() const;
    FQuat MakeSurfaceVisualFrame(const FVector& normal, const FVector& forward) const;
    double GetWalkingSpeed() const;
    double GetWalkingStepHeight() const;
    double GetRouteSampleDistance() const;
    double GetRouteLookAhead() const;
    double GetArrivalDistance() const;
    double GetTargetHeightTolerance() const;
    bool IsWithinTargetRange(const FVector& reference, double distance, double height) const;
    FVector GetTargetReference() const;
    bool HasArrived() const;
    bool HasClearTargetSight(const FVector& a, const FVector& b) const;
    void PauseMovement();
    void UpdatePlayerChase();
    double GetRandomWanderDuration() const;
    void EnterWanderAndChasePhase(bool bChase);
    void UpdateWanderAndChase(float deltaTime);
    void UpdateWander(const FVector& root, const FVector& normal, bool bSurface);
    FVector SelectWanderDirection(const UKMSegmentSurfaceMovementMode& mode, const FVector& root,
        const FVector& normal, const FVector& forward, bool bSurface, bool bStalled);
    bool IsChaseTargetGrounded(const APawn& player) const;
    bool ProjectAirborneChaseTargetHeight(const APawn& player, const FVector& playerLocation, double& outHeight) const;

    void ClearRoute(bool bResetPlanning = true);
    void UpdateRoute(float deltaTime);
    void AdvanceRoute();
    bool TraceFloor(const FVector& point, double up, double down, FVector& outFloor) const;
    bool SampleFloorProfile(const FVector& from, const FVector& to, double up, double down,
        double maxDeviation, TArray<FVector>* outPoints = nullptr) const;
    bool CanWalkBetween(const FVector& from, const FVector& to) const;
    bool FindNavigationRoute(const FVector& startFloor, const FVector& goalFloor, TArray<FVector>& outPoints) const;
    double EstimateRouteTime(TConstArrayView<FVector> points, const UKMSegmentSurfaceMovementMode* surfaceMode = nullptr) const;
    double EstimateDirectTime(const FVector& startFloor, const FVector& goalFloor) const;

    void UpdateMovement(float deltaTime);
    FVector ResolveSurfaceHeading(const FVector& desired, const FVector& normal, float deltaTime);
};
