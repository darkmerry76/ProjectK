#include "Component/KMSegmentMoverComponent.h"
#include "Component/KMSegmentSurfaceMovementMode.h"
#include "Components/SceneComponent.h"

#include "GameFramework/Actor.h"
#include "GameFramework/Pawn.h"
#include "Kismet/GameplayStatics.h"
#include "Engine/World.h"
#include "Engine/EngineTypes.h"
#include "CollisionQueryParams.h"
#include "Components/SkeletalMeshComponent.h"
#include "DrawDebugHelpers.h"

#include <cmath>

void UKMSegmentMoverComponent::BeginPlay()
{
    Super::BeginPlay();
    if (LogMovementDebug)
    {
        UE_LOG(LogTemp, Warning, TEXT("[SegmentMover] BeginPlay Owner=%s Active=%d TickEnabled=%d AutoTest=%d AutoChase=%d"),
            *GetNameSafe(GetOwner()), IsActive(), IsComponentTickEnabled(), AutoTestOnBeginPlay, AutoChasePlayer);
    }

    // Do not start the diagnostic movement in packaged gameplay.
    const UWorld* world = GetWorld();
    if (world && world->WorldType == EWorldType::PIE)
    {
        if (AutoChasePlayer)
        {
            StartPlayerChase();
        }
        else if (AutoTestOnBeginPlay)
        {
            StartAutoTest();
        }
    }
}

void UKMSegmentMoverComponent::StartAutoTest()
{
    PlayerChaseActive = false;
    // Restart from the current actor heading, not a hardcoded world axis.
    CurrentDirection = FVector::ZeroVector;
    if (IsSurfaceMovementActive())
    {
        CurrentDirection=GetSurfaceRootForward();
        ResetHeadPath();
    }
    else
    {
        InitializeDirection();
        ResetHeadPath();
        InitializeHeadPath();
    }
    TestDirection = CurrentDirection;
    TestElapsedTime = 0.0;
    AutoTestActive = true;
    SetDirectionInput(TestDirection);
}

void UKMSegmentMoverComponent::StopAutoTest()
{
    StopSegmentMovement();
}

void UKMSegmentMoverComponent::UpdateAutoTest(float deltaTime)
{
    if (!AutoTestActive)
    {
        return;
    }

    TestElapsedTime += FMath::Max(0.0f, deltaTime);
    const double interval = FMath::Max(0.1f, TestDirectionInterval);
    if (TestElapsedTime >= interval)
    {
        const double steps = std::floor(TestElapsedTime / interval);
        TestElapsedTime = FMath::Fmod(TestElapsedTime, interval);
        const double angle = FMath::DegreesToRadians(
            FMath::Fmod(steps * static_cast<double>(TestTurnAngle), 360.0));
        const bool bSurface=IsSurfaceMovementActive();
        const FVector turnAxis=bSurface?GetSegmentSurfaceNormal():FVector::UpVector;
        const FVector base=bSurface?GetSurfaceRootForward():TestDirection;
        TestDirection = FQuat(turnAxis, angle).RotateVector(base).GetSafeNormal();
        SetDirectionInput(TestDirection);
    }
}

void UKMSegmentMoverComponent::StartPlayerChase()
{
    AutoTestActive = false;
    PlayerChaseActive = true;
    ChaseState = EChaseState::Chase;
    ChaseWaitElapsed = 0.0;
    InitializeDirection();
    PauseChaseMovement();
}

void UKMSegmentMoverComponent::StopPlayerChase()
{
    if (PlayerChaseActive)
    {
        StopSegmentMovement();
    }
}

void UKMSegmentMoverComponent::PauseChaseMovement()
{
    // Do not call StopSegmentMovement: that cancels the chase mode.
    InputMode = EInputMode::Stopped;
    CachedInput = FVector::ZeroVector;
}

void UKMSegmentMoverComponent::UpdatePlayerChase(float deltaTime)
{
    const APawn* player = UGameplayStatics::GetPlayerPawn(this, ChasePlayerIndex);
    const AActor* owner = GetOwner();
    if (!IsValid(player) || !owner || player == owner)
    {
        ChaseState = EChaseState::Chase;
        ChaseWaitElapsed = 0.0;
        PauseChaseMovement();
        return;
    }

    const bool bSurface=IsSurfaceMovementActive();
    if (bSurface==false)
    {
        if (PathInitialized && FVector::Dist(owner->GetActorLocation(), PreviousActorLocation)>TeleportResetDistance)
        {
            ResetHeadPath();
        }
        if (PathInitialized==false && InitializeHeadPath()==false)
        {
            PauseChaseMovement();
            return;
        }
    }

    const FVector reference = bSurface ? GetSurfaceRootPosition() : HeadWorldPosition;
    const FVector playerLocation = player->GetActorLocation();
    const FVector displacement=playerLocation-reference;
    const double distance = bSurface ? displacement.Size()
        : FVector::VectorPlaneProject(displacement,FVector::UpVector).Size();
    const double stopDistance = FMath::Max(0.0f, StopDistance);
    const double resumeDistance = FMath::Max(stopDistance + 1.0,
        static_cast<double>(ResumeDistance));

    switch (ChaseState)
    {
        case EChaseState::Chase:
        {
            if (distance <= stopDistance)
            {
                ChaseState = EChaseState::Idle;
                ChaseWaitElapsed = 0.0;
            }
            break;
        }
        case EChaseState::Idle:
        {
            if (distance >= resumeDistance)
            {
                ChaseState = EChaseState::Wait;
                ChaseWaitElapsed = 0.0;
                if (ResumeDelay <= 0.0f)
                {
                    ChaseState = EChaseState::Chase;
                }
            }
            break;
        }
        case EChaseState::Wait:
        {
            // Returning inside the resume radius cancels the pending pursuit.
            if (distance < resumeDistance)
            {
                ChaseState = EChaseState::Idle;
                ChaseWaitElapsed = 0.0;
            }
            else
            {
                ChaseWaitElapsed += FMath::Max(0.0f, deltaTime);
                if (ChaseWaitElapsed >= FMath::Max(0.0f, ResumeDelay))
                {
                    ChaseState = EChaseState::Chase;
                    ChaseWaitElapsed = 0.0;
                }
            }
            break;
        }
    }

    if (ChaseState == EChaseState::Chase)
    {
        // Refresh the player's position every tick without cancelling chase.
        TargetLocation = playerLocation;
        InputMode = EInputMode::Location;
    }
    else
    {
        PauseChaseMovement();
    }

    if (DrawChaseDebug && GetWorld())
    {
        const TCHAR* state = ChaseState == EChaseState::Chase ? TEXT("Chase")
            : (ChaseState == EChaseState::Idle ? TEXT("Idle") : TEXT("Wait"));
        const FColor color = ChaseState == EChaseState::Chase ? FColor::Green
            : (ChaseState == EChaseState::Idle ? FColor::Yellow : FColor::Orange);
        DrawDebugLine(GetWorld(), reference, playerLocation, color, false, -1.0f);
        DrawDebugString(GetWorld(), reference + FVector::UpVector * 40.0,
            FString::Printf(TEXT("%s | %.0f cm"), state, distance), nullptr, color, 0.0f);
    }
}

void UKMSegmentMoverComponent::InitializeDirection()
{
    if (InputMode != EInputMode::Inherited && !CurrentDirection.IsNearlyZero())
    {
        return;
    }

    const AActor* owner = GetOwner();
    CurrentDirection = owner
        ? FVector::VectorPlaneProject(owner->GetActorForwardVector(),
            FVector::UpVector).GetSafeNormal()
        : FVector::ZeroVector;

    if (CurrentDirection.IsNearlyZero())
    {
        CurrentDirection = FVector::ForwardVector;
    }
}

void UKMSegmentMoverComponent::MoveToLocation(const FVector& targetLocation)
{
    PlayerChaseActive = false;
    AutoTestActive = false;
    InitializeDirection();
    TargetLocation = targetLocation;
    InputMode = EInputMode::Location;
}

void UKMSegmentMoverComponent::MoveToDirection(const FVector& targetDirection)
{
    PlayerChaseActive = false;
    AutoTestActive = false;
    SetDirectionInput(targetDirection);
}

void UKMSegmentMoverComponent::SetDirectionInput(const FVector& targetDirection)
{
    const FVector direction = IsSurfaceMovementActive()
        ? targetDirection.GetSafeNormal()
        : FVector::VectorPlaneProject(targetDirection,FVector::UpVector).GetSafeNormal();

    if (direction.IsNearlyZero())
    {
        StopSegmentMovement();
        return;
    }

    InitializeDirection();
    TargetDirection = direction;
    InputMode = EInputMode::Direction;
}

void UKMSegmentMoverComponent::StopSegmentMovement()
{
    PlayerChaseActive = false;
    AutoTestActive = false;
    InputMode = EInputMode::Stopped;
    CachedInput = FVector::ZeroVector;
}

void UKMSegmentMoverComponent::ReleaseSegmentInput()
{
    PlayerChaseActive = false;
    AutoTestActive = false;
    InputMode = EInputMode::Inherited;
    CachedInput = FVector::ZeroVector;
    CurrentDirection = FVector::ZeroVector;
    ResetHeadPath();
}

FVector UKMSegmentMoverComponent::GetSegmentMoveDirection() const
{
    return CachedInput.GetSafeNormal();
}

bool UKMSegmentMoverComponent::IsSurfaceMovementActive() const
{
    // 5.8 Mover's typed active-mode accessor. Do not guess the state from
    // a component setting: the Mover simulation owns mode changes.
    return GetActiveMode_Mutable<UKMSegmentSurfaceMovementMode>(false)!=nullptr;
}

FVector UKMSegmentMoverComponent::GetSurfaceRootPosition() const
{
    if (const USceneComponent* updated=GetUpdatedComponent())
        return updated->GetComponentLocation();
    return GetOwner()!=nullptr ? GetOwner()->GetActorLocation() : FVector::ZeroVector;
}

FVector UKMSegmentMoverComponent::GetSurfaceRootForward() const
{
    if (const USceneComponent* updated=GetUpdatedComponent())
        return updated->GetForwardVector();
    return GetOwner()!=nullptr ? GetOwner()->GetActorForwardVector() : FVector::ForwardVector;
}

FVector UKMSegmentMoverComponent::GetSegmentSurfaceNormal() const
{
    if (IsSurfaceMovementActive())
    {
        if (const USceneComponent* updated=GetUpdatedComponent())
            return updated->GetUpVector();
    }
    return FVector::UpVector;
}

void UKMSegmentMoverComponent::ResetSurfacePath()
{
    SurfacePathHistory.Reset();
    SurfacePathLivePoint=FKMSegmentPathPoint();
    bHasSurfacePathPoint=false;
}

void UKMSegmentMoverComponent::RecordSurfacePath()
{
    if (IsSurfaceMovementActive()==false) return;
    const FVector position=GetSurfaceRootPosition();
    const FVector normal=GetSegmentSurfaceNormal().GetSafeNormal();
    if (position.ContainsNaN() || normal.IsNearlyZero()) return;
    if (bHasSurfacePathPoint && FVector::Dist(position,SurfacePathLivePoint.Position)>TeleportResetDistance)
        ResetSurfacePath();

    // Record only transforms already committed by the Mover. A corner
    // keeps both face normals; no candidate path is fed to animation here.
    FKMSegmentPathPoint point;point.Position=position;point.Normal=normal;
    if (SurfacePathHistory.IsEmpty())
    {
        SurfacePathHistory.Add(point);
    }
    else
    {
        const FKMSegmentPathPoint& previous=SurfacePathHistory.Last();
        if (FVector::Dist(previous.Position,position)>=FMath::Max(1.0,static_cast<double>(PathSampleDistance))
            || FVector::DotProduct(previous.Normal,normal)<0.998)
        {
            if (bHasSurfacePathPoint && FVector::DotProduct(previous.Normal,normal)<0.998
                && FVector::Dist(previous.Position,SurfacePathLivePoint.Position)>UE_SMALL_NUMBER)
                SurfacePathHistory.Add(SurfacePathLivePoint);
            SurfacePathHistory.Add(point);
        }
    }
    SurfacePathLivePoint=point;
    bHasSurfacePathPoint=true;
    const int32 excess=SurfacePathHistory.Num()-FMath::Max(32,MaxPathPoints);
    if (excess>0) SurfacePathHistory.RemoveAt(0,excess);
}

TArray<FKMSegmentPathPoint> UKMSegmentMoverComponent::GetSurfacePathHistory() const
{
    TArray<FKMSegmentPathPoint> result=SurfacePathHistory;
    if (bHasSurfacePathPoint && (result.IsEmpty()
        || result.Last().Position.Equals(SurfacePathLivePoint.Position)==false
        || FVector::DotProduct(result.Last().Normal,SurfacePathLivePoint.Normal)<0.998))
        result.Add(SurfacePathLivePoint);
    return result;
}

void UKMSegmentMoverComponent::UpdateSurfaceSteering(float deltaTime)
{
    if (InputMode==EInputMode::Inherited || InputMode==EInputMode::Stopped) return;
    const FVector position=GetSurfaceRootPosition();
    const FVector normal=GetSegmentSurfaceNormal();
    const FVector forward=FVector::VectorPlaneProject(GetSurfaceRootForward(),normal).GetSafeNormal();
    FVector request=TargetDirection;
    if (InputMode==EInputMode::Location)
    {
        request=TargetLocation-position;
        const double arrival=PlayerChaseActive?FMath::Max(0.f,StopDistance):FMath::Max(0.f,ArrivalDistance);
        if (request.Size()<=arrival)
        {
            if (PlayerChaseActive) { ChaseState=EChaseState::Idle; ChaseWaitElapsed=0.0;PauseChaseMovement(); }
            else StopSegmentMovement();
            return;
        }
        // When a target lies beyond an obstacle, direct height-to-target
        // steering would turn the climbing creature back down the near face.
        // Keep the transported heading while that wall occludes the target.
        const FVector horizontal=FVector::VectorPlaneProject(request,FVector::UpVector).GetSafeNormal();
        if (FMath::Abs(normal.Z)<0.65 && FVector::DotProduct(horizontal,normal)<-0.20)
            request=forward;
        else if (FMath::Abs(normal.Z)<0.65 && forward.Z<-0.5
            && request.Z<0.0)
            request=forward;
    }
    FVector desired=FVector::VectorPlaneProject(request,normal).GetSafeNormal();
    if (desired.IsNearlyZero() && (FVector::DotProduct(request,normal)<-UE_SMALL_NUMBER
        || (FMath::Abs(normal.Z)<0.65 && request.IsNearlyZero()==false))) desired=forward;
    if (desired.IsNearlyZero() || forward.IsNearlyZero()) { CachedInput=FVector::ZeroVector;return; }
    const double dot=FMath::Clamp(FVector::DotProduct(forward,desired),-1.0,1.0);
    const double cross=FVector::DotProduct(normal,FVector::CrossProduct(forward,desired));
    const double angle=dot<0.0 && FMath::Abs(cross)<UE_SMALL_NUMBER?UE_PI:FMath::Atan2(cross,dot);
    const double limit=FMath::DegreesToRadians(static_cast<double>(FMath::Max(0.f,TurnSpeed))*FMath::Max(0.f,deltaTime));
    CurrentDirection=FQuat(normal,FMath::Clamp(angle,-limit,limit)).RotateVector(forward).GetSafeNormal();
    CachedInput=CurrentDirection*FMath::Clamp(MoveInputScale,0.f,1.f);
}

FVector UKMSegmentMoverComponent::ConsumeInputVector() const
{
    if (LogMovementDebug)
    {
        ++DebugInputReads;
    }
    if (InputMode == EInputMode::Inherited)
    {
        return Super::ConsumeInputVector();
    }

    return CachedInput;
}

void UKMSegmentMoverComponent::TickComponent(float deltaTime,
    ELevelTick tickType, FActorComponentTickFunction* thisTickFunction)
{
    const FVector actorBefore = GetOwner() ? GetOwner()->GetActorLocation() : FVector::ZeroVector;
    DebugTravel = 0.0;
    DebugLagScale = 0.0;
    const bool bSurface=IsSurfaceMovementActive();
    if (bSurface!=bWasSurfaceMovementActive)
    {
        // SpineFollow's legacy virtual-head contract must not silently
        // consume a new root-centered history.
        ResetHeadPath();
        if (bSurface) ResetSurfacePath();
        CurrentDirection=bSurface?GetSurfaceRootForward():FVector::ZeroVector;
        bWasSurfaceMovementActive=bSurface;
        if (LogMovementDebug)
        {
            UE_LOG(LogTemp, Log, TEXT("[SegmentMover] SurfaceActive=%d Owner=%s"),
                static_cast<int32>(bSurface), *GetNameSafe(GetOwner()));
        }
    }
    if (PlayerChaseActive)
    {
        UpdatePlayerChase(deltaTime);
    }
    else
    {
        UpdateAutoTest(deltaTime);
    }
    if (bSurface)
    {
        // Record before/after Super without predicting or double-moving
        // the actual actor. A separately ticking backend is also captured
        // at the next component tick.
        RecordSurfacePath();
        UpdateSurfaceSteering(deltaTime);
        Super::TickComponent(deltaTime,tickType,thisTickFunction);
        RecordSurfacePath();
        if (LogMovementDebug)
        {
            DebugElapsed+=FMath::Max(0.f,deltaTime);
            if (DebugElapsed>=FMath::Max(0.1f,MovementDebugInterval))
            {
                DebugElapsed=0.0;
                const AActor* owner=GetOwner();
                UE_LOG(LogTemp, Log,
                    TEXT("[SegmentMover] Surface Input=%s Root=%s Up=%s Velocity=%s InputReads=%d"),
                    *CachedInput.ToString(),*GetSurfaceRootPosition().ToString(),*GetSegmentSurfaceNormal().ToString(),
                    *(owner!=nullptr?owner->GetVelocity():FVector::ZeroVector).ToString(),DebugInputReads);
                DebugInputReads=0;
            }
        }
        if (DrawSurfacePathDebug && GetWorld())
        {
            const TArray<FKMSegmentPathPoint> path=GetSurfacePathHistory();
            for (int32 index=1;index<path.Num();++index)
                DrawDebugLine(GetWorld(),path[index-1].Position,path[index].Position,FColor::Cyan,false,-1.f,0,2.f);
            const FVector position=GetSurfaceRootPosition();
            DrawDebugLine(GetWorld(),position,position+GetSegmentSurfaceNormal()*80.0,FColor::Green,false,-1.f,0,3.f);
            DrawDebugLine(GetWorld(),position,position+GetSurfaceRootForward()*80.0,FColor::Yellow,false,-1.f,0,3.f);
        }
        return;
    }
    // Update only the live head when vertical movement occurs while stopped.
    if (PathInitialized && InputMode == EInputMode::Stopped)
    {
        if (const AActor* owner = GetOwner())
        {
            const FVector actorLocation = owner->GetActorLocation();
            if (FVector::Dist(actorLocation, PreviousActorLocation) <= TeleportResetDistance)
            {
                SyncPathHeight(actorLocation);
                if (PreserveWorldPathHeight)
                {
                    AppendHeadPath(ResolveHeadHeight(HeadWorldPosition, actorLocation, deltaTime));
                    RootPathTarget = SampleHeadPath(EffectiveHeadDistance) - HeadHeightOffset;
                }
            }
            else
            {
                ResetHeadPath();
            }
        }
    }
    UpdateSteering(deltaTime);
    DrawHeadPath();
    Super::TickComponent(deltaTime, tickType, thisTickFunction);
    LogMovementState(deltaTime, actorBefore);
}

void UKMSegmentMoverComponent::LogMovementState(float deltaTime, const FVector& actorBefore)
{
    if (!LogMovementDebug)
    {
        DebugElapsed = 0.0;
        DebugInputReads = 0;
        return;
    }
    DebugElapsed += FMath::Max(0.0f, deltaTime);
    if (DebugElapsed < FMath::Max(0.1f, MovementDebugInterval))
    {
        return;
    }
    DebugElapsed = 0.0;
    const AActor* owner = GetOwner();
    if (!owner)
    {
        return;
    }
    const FVector actorAfter = owner->GetActorLocation();
    const TCHAR* mode = InputMode == EInputMode::Inherited ? TEXT("Inherited") :
        InputMode == EInputMode::Stopped ? TEXT("Stopped") :
        InputMode == EInputMode::Direction ? TEXT("Direction") : TEXT("Location");
    const TCHAR* chase = !PlayerChaseActive ? TEXT("Off") :
        ChaseState == EChaseState::Chase ? TEXT("Chase") :
        ChaseState == EChaseState::Idle ? TEXT("Idle") : TEXT("Wait");
    UE_LOG(LogTemp, Warning,
        TEXT("[SegmentMover] Owner=%s Mode=%s Chase=%s AutoTest=%d Path=%d Points=%d Distance=%.3f LagScale=%.3f Travel=%.3f InputReads=%d"),
        *GetNameSafe(owner), mode, chase, AutoTestActive, PathInitialized, HeadPathHistory.Num(),
        EffectiveHeadDistance, DebugLagScale, DebugTravel, DebugInputReads);
    UE_LOG(LogTemp, Warning,
        TEXT("[SegmentMover] Actor=%s ActorDelta=%s Velocity=%s Head=%s RootTarget=%s Dir=%s Input=%s Target=%s"),
        *actorAfter.ToString(), *(actorAfter - actorBefore).ToString(), *owner->GetVelocity().ToString(),
        *HeadWorldPosition.ToString(), *RootPathTarget.ToString(), *CurrentDirection.ToString(),
        *CachedInput.ToString(), *TargetLocation.ToString());
    DebugInputReads = 0;
}

void UKMSegmentMoverComponent::UpdateSteering(float deltaTime)
{
    if (InputMode == EInputMode::Inherited || InputMode == EInputMode::Stopped)
    {
        return;
    }

    const AActor* owner = GetOwner();
    if (!owner)
    {
        CachedInput = FVector::ZeroVector;
        return;
    }

    if (!PathInitialized && !InitializeHeadPath())
    {
        CachedInput = FVector::ZeroVector;
        return;
    }

    const FVector actorLocation = owner->GetActorLocation();
    if (FVector::Dist(actorLocation, PreviousActorLocation) > TeleportResetDistance)
    {
        ResetHeadPath();
        if (!InitializeHeadPath())
        {
            CachedInput = FVector::ZeroVector;
            return;
        }
    }
    SyncPathHeight(actorLocation);

    FVector desiredDirection = TargetDirection;
    if (InputMode == EInputMode::Location)
    {
        const FVector displacement = FVector::VectorPlaneProject(
            TargetLocation - HeadWorldPosition, FVector::UpVector);

        const double arrival = PlayerChaseActive
            ? FMath::Max(0.0f, StopDistance)
            : FMath::Max(0.0f, ArrivalDistance);

        if (displacement.Size() <= arrival || displacement.IsNearlyZero())
        {
            if (PreserveWorldPathHeight)
            {
                AppendHeadPath(ResolveHeadHeight(HeadWorldPosition, actorLocation, deltaTime));
                RootPathTarget = SampleHeadPath(EffectiveHeadDistance) - HeadHeightOffset;
            }
            if (PlayerChaseActive)
            {
                ChaseState = EChaseState::Idle;
                ChaseWaitElapsed = 0.0;
                PauseChaseMovement();
            }
            else
            {
                StopSegmentMovement();
            }
            return;
        }

        desiredDirection = displacement.GetSafeNormal();
    }

    InitializeDirection();

    const double dot = FMath::Clamp(
        FVector::DotProduct(CurrentDirection, desiredDirection), -1.0, 1.0);
    const double cross = FVector::DotProduct(FVector::UpVector,
        FVector::CrossProduct(CurrentDirection, desiredDirection));

    const double angle = dot < 0.0 && FMath::Abs(cross) < UE_SMALL_NUMBER
        ? UE_PI
        : FMath::Atan2(cross, dot);

    const double maxAngle = FMath::DegreesToRadians(
        static_cast<double>(FMath::Max(0.0f, TurnSpeed))
        * FMath::Max(0.0f, deltaTime));

    const double turnAngle = FMath::Clamp(angle, -maxAngle, maxAngle);
    CurrentDirection = FQuat(FVector::UpVector, turnAngle)
        .RotateVector(CurrentDirection).GetSafeNormal();

    // Do not advance the virtual head indefinitely when the actual mover is blocked.
    const double lag = FVector::VectorPlaneProject(
        RootPathTarget - actorLocation, FVector::UpVector).Size();
    const double lagScale = FMath::Clamp(1.0 - lag /
        FMath::Max(1.0, static_cast<double>(MaxRootLag)), 0.0, 1.0);
    const double travel = FMath::Max(0.0f, deltaTime) * HeadMoveSpeed *
        FMath::Clamp(MoveInputScale, 0.0f, 1.0f) * lagScale;

    DebugLagScale = lagScale;
    DebugTravel = travel;

    // Substep path recording at approximately fixed spatial intervals.
    FVector nextHead = HeadWorldPosition + CurrentDirection * travel;
    if (PreserveWorldPathHeight)
    {
        nextHead = ResolveHeadHeight(nextHead, actorLocation, deltaTime);
    }
    AppendHeadPath(nextHead);
    RootPathTarget = SampleHeadPath(EffectiveHeadDistance) - HeadHeightOffset;

    const FVector rootError = FVector::VectorPlaneProject(
        RootPathTarget - actorLocation, FVector::UpVector);
    const double inputStrength = FMath::Clamp(rootError.Size() /
        FMath::Max(1.0, static_cast<double>(RootFullInputDistance)), 0.0, 1.0);
    CachedInput = rootError.GetSafeNormal() * inputStrength *
        FMath::Clamp(MoveInputScale, 0.0f, 1.0f);
}

void UKMSegmentMoverComponent::SyncPathHeight(const FVector& actorLocation)
{
    const double deltaZ = actorLocation.Z - PreviousActorLocation.Z;
    PreviousActorLocation = actorLocation;
    LastActorDeltaZ = deltaZ;

    if (PreserveWorldPathHeight || deltaZ == 0.0)
    {
        return;
    }

    // Flat-ground test: translate the entire history without changing its shape.
    const FVector heightDelta(0.0, 0.0, deltaZ);
    HeadWorldPosition += heightDelta;
    LastPathSample += heightDelta;
    RootPathTarget += heightDelta;

    for (FKMSegmentPathPoint& point : HeadPathHistory)
    {
        point.Position += heightDelta;
    }
}

bool UKMSegmentMoverComponent::TraceGround(const FVector& position, double& outHeight) const
{
    UWorld* world = GetWorld();
    if (!world || !GetOwner()) return false;
    FCollisionQueryParams params(SCENE_QUERY_STAT(SegmentHeadGround), false, GetOwner());
    FHitResult hit;
    const FVector start = position + FVector::UpVector * GroundTraceUp;
    const FVector end = position - FVector::UpVector * GroundTraceDown;
    if (!world->LineTraceSingleByChannel(hit, start, end, GroundTraceChannel, params)) return false;
    outHeight = hit.ImpactPoint.Z;
    return true;
}

FVector UKMSegmentMoverComponent::ResolveHeadHeight(const FVector& candidate, const FVector& actorLocation, float deltaTime)
{
    FVector result = candidate;
    result.Z = actorLocation.Z + HeadHeightOffset.Z;
    double groundZ = 0.0;
    FVector probe(candidate.X, candidate.Y, actorLocation.Z);
    if (TraceHeadGround && HasGroundCalibration && TraceGround(probe, groundZ))
    {
        result.Z = groundZ + ActorGroundClearance + HeadHeightOffset.Z;
    }
    RawHeadZ = result.Z;
    if (!EnableVisualHeightSmoothing)
    {
        VisualHeadZ = RawHeadZ;
        VisualHeightVelocity = 0.0;
        return result;
    }

    // Integrate a bounded velocity servo in world space, before path recording.
    // Substeps avoid frame-rate-dependent overshoot during a step-up.
    double remaining = FMath::Clamp(static_cast<double>(deltaTime), 0.0, 0.25);
    const double acceleration = FMath::Max(1.0, static_cast<double>(MaxHeightAcceleration));
    while (remaining > UE_SMALL_NUMBER)
    {
        const double dt = FMath::Min(remaining, 1.0 / 120.0);
        remaining -= dt;
        const double error = RawHeadZ - VisualHeadZ;
        const bool rising = error >= 0.0;
        const double smoothTime = rising ? RiseSmoothTime : FallSmoothTime;
        // Zero fall time explicitly restores the original unfiltered descent.
        if (!rising && smoothTime <= UE_SMALL_NUMBER)
        {
            VisualHeadZ = RawHeadZ;
            VisualHeightVelocity = 0.0;
            break;
        }
        const double maxSpeed = FMath::Max(1.0, static_cast<double>(rising ? MaxVisualRiseSpeed : MaxVisualFallSpeed));
        const double brakingSpeed = FMath::Sqrt(2.0 * acceleration * FMath::Abs(error));
        const double desiredSpeed = FMath::Min(maxSpeed, FMath::Min(brakingSpeed,
            FMath::Abs(error) / FMath::Max(0.001, smoothTime)));
        const double desiredVelocity = rising ? desiredSpeed : -desiredSpeed;
        const double oldVelocity = VisualHeightVelocity;
        VisualHeightVelocity += FMath::Clamp(desiredVelocity - VisualHeightVelocity,
            -acceleration * dt, acceleration * dt);
        const double step = (oldVelocity + VisualHeightVelocity) * 0.5 * dt;
        if (FMath::Abs(error) <= 0.001 || (step * error > 0.0 && FMath::Abs(step) >= FMath::Abs(error)))
        {
            VisualHeadZ = RawHeadZ;
            VisualHeightVelocity = 0.0;
            break;
        }
        VisualHeadZ += step;
    }
    result.Z = VisualHeadZ;
    if (LogVerticalDebug)
    {
        UE_LOG(LogTemp, Log, TEXT("[SegmentVertical] ActorZ=%.3f DeltaZ=%.3f RawHeadZ=%.3f VisualHeadZ=%.3f Vz=%.3f"),
            actorLocation.Z, LastActorDeltaZ, RawHeadZ, VisualHeadZ, VisualHeightVelocity);
    }
    return result;
}

void UKMSegmentMoverComponent::ResetHeadPath()
{
    PathInitialized = false;
    HasGroundCalibration = false;
    VisualHeightVelocity = 0.0;
    LastActorDeltaZ = 0.0;
    HeadPathHistory.Reset();
}

bool UKMSegmentMoverComponent::InitializeHeadPath()
{
    const AActor* owner = GetOwner();
    if (!owner)
    {
        return false;
    }

    const FVector origin = owner->GetActorLocation();
    FVector head = origin;
    const USkeletalMeshComponent* headMesh = nullptr;
    TArray<USkeletalMeshComponent*> meshes;
    owner->GetComponents(meshes);
    for (const USkeletalMeshComponent* mesh : meshes)
    {
        if (mesh && mesh->DoesSocketExist(HeadBoneName))
        {
            head = mesh->GetSocketLocation(HeadBoneName);
            headMesh = mesh;
            break;
        }
    }

    if (!headMesh)
    {
        UE_LOG(LogTemp, Warning, TEXT("SegmentMover: head bone/socket '%s' not found."), *HeadBoneName.ToString());
        return false;
    }

    const FVector offset = FVector::VectorPlaneProject(head - origin, FVector::UpVector);
    EffectiveHeadDistance = HeadToRootDistance > 0.0f
        ? HeadToRootDistance : offset.Size();

    // A head directly above the actor origin is a valid zero-distance setup.
    HeadHeightOffset = FVector::UpVector * (head.Z - origin.Z);
    FVector initialDirection = offset.GetSafeNormal();
    if (initialDirection.IsNearlyZero() && headMesh->DoesSocketExist(NeckBoneName))
    {
        initialDirection = FVector::VectorPlaneProject(
            head - headMesh->GetSocketLocation(NeckBoneName), FVector::UpVector).GetSafeNormal();
    }
    if (initialDirection.IsNearlyZero())
    {
        InitializeDirection();
        initialDirection = CurrentDirection.GetSafeNormal();
    }
    if (initialDirection.IsNearlyZero())
    {
        initialDirection = FVector::ForwardVector;
    }
    HeadWorldPosition = origin + HeadHeightOffset + initialDirection * EffectiveHeadDistance;
    VisualHeadZ = RawHeadZ = HeadWorldPosition.Z;
    VisualHeightVelocity = 0.0;
    LastActorDeltaZ = 0.0;
    CurrentDirection = initialDirection;
    RootPathTarget = origin;
    PreviousActorLocation = origin;
    HeadPathHistory.Reset();
    double initialGroundZ = 0.0;
    HasGroundCalibration = TraceHeadGround && TraceGround(origin, initialGroundZ);
    ActorGroundClearance = HasGroundCalibration ? origin.Z - initialGroundZ : 0.0;
    if (PreserveWorldPathHeight && InitialHistoryLength > 0.0f)
    {
        FKMSegmentPathPoint seed;
        seed.Position = origin + HeadHeightOffset - initialDirection * InitialHistoryLength;
        HeadPathHistory.Add(seed);
    }

    // Seed a straight historical path behind the head, including the root.
    const double spacing = FMath::Max(1.0, static_cast<double>(PathSampleDistance));
    const int32 count = FMath::Clamp(FMath::CeilToInt(EffectiveHeadDistance / spacing) + 1,
        1, FMath::Max(32, MaxPathPoints));
    for (int32 index = 0; index < count; ++index)
    {
        FKMSegmentPathPoint point;
        point.Position = FMath::Lerp(origin + HeadHeightOffset, HeadWorldPosition,
            count > 1 ? static_cast<double>(index) / (count - 1) : 1.0);
        HeadPathHistory.Add(point);
    }
    LastPathSample = HeadWorldPosition;
    PathInitialized = true;

    UE_LOG(LogTemp, Warning,
        TEXT("[SegmentMover] Origin=%s Head=%s HeightOffset=%s PathHead=%s"),
        *origin.ToString(), *head.ToString(), *HeadHeightOffset.ToString(),
        *HeadWorldPosition.ToString());

    return true;
}

void UKMSegmentMoverComponent::AppendHeadPath(const FVector& position)
{
    const double spacing = FMath::Max(1.0, static_cast<double>(PathSampleDistance));
    // Preserve a corner at the old live endpoint before recording a new direction.
    if (PreserveWorldPathHeight)
    {
        const FVector pending = HeadWorldPosition - LastPathSample;
        const FVector next = position - HeadWorldPosition;
        if (!pending.IsNearlyZero() && !next.IsNearlyZero() &&
            FVector::DotProduct(pending.GetSafeNormal(), next.GetSafeNormal()) < 0.98)
        {
            FKMSegmentPathPoint corner;
            corner.Position = HeadWorldPosition;
            HeadPathHistory.Add(corner);
            LastPathSample = HeadWorldPosition;
        }
    }
    FVector delta = position - LastPathSample;
    // Keep a live endpoint separately from the fixed-distance history samples.
    while (delta.Size() >= spacing)
    {
        LastPathSample += delta.GetSafeNormal() * spacing;
        FKMSegmentPathPoint point;
        point.Position = LastPathSample;
        HeadPathHistory.Add(point);
        delta = position - LastPathSample;
    }
    HeadWorldPosition = position;
    const int32 excess = HeadPathHistory.Num() - FMath::Max(32, MaxPathPoints);
    if (excess > 0)
    {
        HeadPathHistory.RemoveAt(0, excess);
    }
}

FVector UKMSegmentMoverComponent::SampleHeadPath(double distance) const
{
    FVector newer = HeadWorldPosition;
    double remaining = FMath::Max(0.0, distance);
    for (int32 index = HeadPathHistory.Num() - 1; index >= 0; --index)
    {
        const FVector older = HeadPathHistory[index].Position;
        const double length = FVector::Dist(newer, older);
        if (length > UE_SMALL_NUMBER && remaining <= length)
        {
            return FMath::Lerp(newer, older, remaining / length);
        }
        remaining -= length;
        newer = older;
    }
    return newer;
}

void UKMSegmentMoverComponent::DrawHeadPath() const
{
    if (!DrawPathDebug || !PathInitialized || !GetWorld())
    {
        return;
    }
    for (int32 index = 1; index < HeadPathHistory.Num(); ++index)
    {
        DrawDebugLine(GetWorld(), HeadPathHistory[index - 1].Position,
            HeadPathHistory[index].Position, FColor::Cyan, false, -1.0f, 0, 2.0f);
    }
    DrawDebugSphere(GetWorld(), HeadWorldPosition, 18.0f, 12, FColor::Green, false, -1.0f);
    DrawDebugSphere(GetWorld(), RootPathTarget, 15.0f, 12, FColor::Yellow, false, -1.0f);
    if (GetOwner())
    {
        DrawDebugLine(GetWorld(), GetOwner()->GetActorLocation(), RootPathTarget,
            FColor::Yellow, false, -1.0f, 0, 2.0f);
    }
}

TArray<FKMSegmentPathPoint> UKMSegmentMoverComponent::GetHeadPathHistory() const
{
    TArray<FKMSegmentPathPoint> result = HeadPathHistory;
    if (PathInitialized && (result.IsEmpty() ||
        !result.Last().Position.Equals(HeadWorldPosition)))
    {
        FKMSegmentPathPoint point;
        point.Position = HeadWorldPosition;
        result.Add(point);
    }
    return result;
}
