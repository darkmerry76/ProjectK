#include "Component/KMSegmentMoverComponent.h"
#include "Component/KMSegmentSurfaceMovementMode.h"
#include "Components/SceneComponent.h"
#include "Backends/MoverStandaloneLiaison.h"
#include "Engine/Level.h"

#include "GameFramework/Actor.h"
#include "GameFramework/Pawn.h"
#include "GameFramework/CharacterMovementComponent.h"
#include "Kismet/GameplayStatics.h"
#include "Engine/World.h"
#include "Engine/EngineTypes.h"
#include "CollisionQueryParams.h"
#include "Components/SkeletalMeshComponent.h"
#include "Engine/SkeletalMesh.h"
#include "DrawDebugHelpers.h"
#include "CoreGlobals.h"
#include "HAL/PlatformTime.h"
#include "Math/RotationMatrix.h"
#include "Components/PrimitiveComponent.h"
#include "Components/CapsuleComponent.h"
#include "DefaultMovementSet/Settings/CommonLegacyMovementSettings.h"
#include "NavigationSystem.h"
#include "NavigationData.h"

#include <type_traits>

namespace
{
    constexpr double RouteQueryInterval = 0.20;
    constexpr double SurfaceQueryInterval = 0.12;
    constexpr double AirProjectionDepth = 1200.0;
    constexpr int32 MaxRouteSamples = 48;
    constexpr double FloorNormalDot = 0.65;
    constexpr double MinInputScale = 0.30;
    constexpr double HistoryNormalDot = 0.99999;
    constexpr double SurfaceHistoryNormalDot = 0.998;
    constexpr double Skin = UKMSegmentSurfaceMovementMode::SurfaceSkin;
    constexpr double MaxClimbHeight = UKMSegmentSurfaceMovementMode::MaxStepOverHeight;
    constexpr double SubstepDistance = UKMSegmentSurfaceMovementMode::MaxSubstepDistance;
    constexpr int32 WanderDirectionSamples = 8;

    bool IsTraversableSurfaceRoute(EKMSegmentSurfaceRouteStatus status)
    {
        return status == EKMSegmentSurfaceRouteStatus::Clear || status == EKMSegmentSurfaceRouteStatus::Corner
            || status == EKMSegmentSurfaceRouteStatus::Step;
    }

    const UCapsuleComponent* FindCapsule(const AActor& actor)
    {
        const UCapsuleComponent* capsule = Cast<UCapsuleComponent>(actor.GetRootComponent());
        if (capsule == nullptr)
        {
            capsule = actor.FindComponentByClass<UCapsuleComponent>();
        }
        return capsule != nullptr && capsule->GetWorld() != nullptr && capsule->IsQueryCollisionEnabled() == true
            ? capsule : nullptr;
    }

    USkeletalMeshComponent* FindSegmentMesh(const AActor& actor, FName boneName, const USceneComponent* ignored = nullptr)
    {
        TArray<USkeletalMeshComponent*> meshes;
        actor.GetComponents(meshes);
        for (USkeletalMeshComponent* mesh : meshes)
        {
            if (IsValid(mesh) == true && mesh != ignored && mesh->DoesSocketExist(boneName) == true)
            {
                return mesh;
            }
        }
        return nullptr;
    }

    struct FSegmentCollisionQuery : FKMSegmentCollisionQuery
    {
        using FKMSegmentCollisionQuery::FKMSegmentCollisionQuery;

        bool TraceFloor(const FVector& point, double up, double down, FVector& outFloor,
            bool bStaticOnly = true) const
        {
            FHitResult hit;
            if (TraceRaw(point + FVector::UpVector * up, point - FVector::UpVector * down, hit) == false
                || hit.bStartPenetrating == true || hit.ImpactNormal.Z < FloorNormalDot
                || (bStaticOnly == true && (hit.GetComponent() == nullptr
                    || hit.GetComponent()->Mobility == EComponentMobility::Movable)))
            {
                return false;
            }
            outFloor = hit.ImpactPoint;
            return true;
        }

        bool HasClearSight(const FVector& a, const FVector& b, const FVector& target) const
        {
            FHitResult hit;
            return World != nullptr && TraceRaw(a, target, hit) == false && TraceRaw(b, target, hit) == false;
        }

    };

    bool HasPathPointChanged(const FKMSegmentPathPoint& last, const FKMSegmentPathPoint& point,
        double minDistance, double minNormalDot)
    {
        return FVector::DistSquared(last.Position, point.Position) > FMath::Square(minDistance)
            || FVector::DotProduct(last.Normal, point.Normal) < minNormalDot;
    }

    void PushPathPoint(TArray<FKMSegmentPathPoint>& points, const FKMSegmentPathPoint& point,
        double minDistance, double minNormalDot)
    {
        if (points.IsEmpty() == true || HasPathPointChanged(points.Last(), point, minDistance, minNormalDot) == true)
        {
            points.Add(point);
        }
    }

    void TrimPath(TArray<FKMSegmentPathPoint>& points, int32 capacity)
    {
        const int32 excess = points.Num() - capacity;
        if (excess > 0)
        {
            points.RemoveAt(0, excess, EAllowShrinking::No);
        }
    }

    TArray<FKMSegmentPathPoint> CopyPath(const TArray<FKMSegmentPathPoint>& points,
        const FKMSegmentPathPoint& live, bool bHasLive, double minNormalDot)
    {
        TArray<FKMSegmentPathPoint> result = points;
        if (bHasLive == true)
        {
            PushPathPoint(result, live, UE_KINDA_SMALL_NUMBER, minNormalDot);
        }
        return result;
    }

    FKMSegmentPathPoint MakePathPoint(const FVector& position, const FVector& normal)
    {
        FKMSegmentPathPoint point;
        point.Position = position;
        point.Normal = normal;
        return point;
    }

    double GetParentBoneDistance(const TArray<FTransform>& poses, const FTransform& transform,
        int32 index, int32 parent)
    {
        return parent == INDEX_NONE ? 0.0
            : transform.TransformVector(poses[index].GetLocation() - poses[parent].GetLocation()).Size();
    }

    double GetBoneDistance(const USkeletalMeshComponent& mesh, FName fromBone, FName toBone)
    {
        const USkeletalMesh* asset = mesh.GetSkeletalMeshAsset();
        if (asset == nullptr) return -1.0;
        const FReferenceSkeleton& skeleton = asset->GetRefSkeleton();
        const int32 from = skeleton.FindBoneIndex(fromBone);
        const int32 to = skeleton.FindBoneIndex(toBone);
        if (from == INDEX_NONE || to == INDEX_NONE || from == to) return -1.0;
        const TArray<FTransform>& localPose = skeleton.GetRefBonePose();
        TArray<FTransform> poses;
        poses.SetNum(localPose.Num());
        for (int32 index = 0; index < localPose.Num(); ++index)
        {
            const int32 parent = skeleton.GetParentIndex(index);
            poses[index] = parent != INDEX_NONE ? localPose[index] * poses[parent] : localPose[index];
        }
        const FTransform transform = mesh.GetComponentTransform();
        TMap<int32, double> distances;
        double distance = 0.0;
        for (int32 index = from; index != INDEX_NONE;)
        {
            distances.Add(index, distance);
            const int32 parent = skeleton.GetParentIndex(index);
            distance += GetParentBoneDistance(poses, transform, index, parent);
            index = parent;
        }
        distance = 0.0;
        for (int32 index = to; index != INDEX_NONE;)
        {
            if (const double* shared = distances.Find(index))
            {
                const double total = *shared + distance;
                return total < TNumericLimits<double>::Max() ? total : -1.0;
            }
            const int32 parent = skeleton.GetParentIndex(index);
            distance += GetParentBoneDistance(poses, transform, index, parent);
            index = parent;
        }
        return -1.0;
    }

    template<typename T>
    FTickFunction* ResolveSegmentApplyTick(const T& tickRef, UObject* fallbackOwner, UObject*& tickOwner)
    {
        if constexpr (std::is_pointer_v<T>)
        {
            tickOwner = fallbackOwner;
            return tickRef;
        }
        else
        {
            tickOwner = tickRef.Owner.Get();
            return tickRef.TickFunction;
        }
    }

    bool DependsOnSegmentTick(FTickFunction* tick, FTickFunction* dependency)
    {
        TArray<FTickFunction*> pending;
        TSet<FTickFunction*> visited;
        if (tick != nullptr)
        {
            pending.Add(tick);
        }

        while (pending.IsEmpty() == false)
        {
            FTickFunction* current = pending.Pop(EAllowShrinking::No);
            if (current == dependency)
            {
                return true;
            }
            if (visited.Contains(current) == true)
            {
                continue;
            }
            visited.Add(current);
            for (FTickPrerequisite& prerequisite : current->GetPrerequisites())
            {
                if (FTickFunction* next = prerequisite.Get())
                {
                    pending.Add(next);
                }
            }
        }
        return false;
    }
}

void FKMSegmentPostMovementTickFunction::ExecuteTick(float deltaTime, ELevelTick tickType,
    ENamedThreads::Type currentThread, const FGraphEventRef& completionGraphEvent)
{
    if (UKMSegmentMoverComponent* mover = Target.Get())
    {
        mover->TickSegmentVisualPose(deltaTime);
    }
}

FString FKMSegmentPostMovementTickFunction::DiagnosticMessage()
{
    return GetNameSafe(Target.Get()) + TEXT("[SegmentPostMovement]");
}

void UKMSegmentMoverComponent::BindSegmentVisualTick()
{
    if (bHasAttemptedVisualTickBinding == true)
    {
        return;
    }
    bHasAttemptedVisualTickBinding = true;

    AActor* owner = GetOwner();
    if (owner == nullptr || owner->GetLevel() == nullptr)
    {
        return;
    }

    USkeletalMeshComponent* visualMesh = FindSegmentMesh(*owner, HeadBoneName, GetUpdatedComponent());

    UMoverStandaloneLiaisonComponent* liaison =
        Cast<UMoverStandaloneLiaisonComponent>(BackendLiaisonComp.GetObject());
    if (visualMesh == nullptr || liaison == nullptr)
    {
        return;
    }

    UObject* tickOwner = nullptr;
    FTickFunction* applyTick = ResolveSegmentApplyTick(
        liaison->FindTickFunction(EMoverTickPhase::ApplyState), liaison, tickOwner);
    if (applyTick == nullptr || tickOwner == nullptr
        || applyTick->IsTickFunctionRegistered() == false)
    {
        return;
    }

    if (DependsOnSegmentTick(applyTick, &visualMesh->PrimaryComponentTick) == true
        || DependsOnSegmentTick(&PrimaryComponentTick, &visualMesh->PrimaryComponentTick) == true)
    {
        UE_LOG(LogTemp, Warning, TEXT("[SegmentVisual] Tick dependency conflict: %s"), *GetNameSafe(owner));
        return;
    }

    SegmentVisualMesh = visualMesh;
    ApplyStateTickOwner = tickOwner;
    ApplyStateTick = applyTick;
    SegmentVisualOriginalRelative = visualMesh->GetRelativeTransform();
    SegmentVisualWorldRotation = visualMesh->GetComponentQuat();
    SegmentVisualWorldOffset = visualMesh->GetComponentLocation() - GetSurfaceRootPosition();
    bWasVisualAbsoluteRotation = visualMesh->IsUsingAbsoluteRotation();

    PostMovementTick.Target = this;
    PostMovementTick.TickGroup = TG_PrePhysics;
    PostMovementTick.EndTickGroup = TG_PrePhysics;
    PostMovementTick.bCanEverTick = true;
    PostMovementTick.bStartWithTickEnabled = true;
    PostMovementTick.bRunOnAnyThread = false;
    PostMovementTick.AddPrerequisite(this, PrimaryComponentTick);
    PostMovementTick.AddPrerequisite(tickOwner, *applyTick);
    visualMesh->PrimaryComponentTick.AddPrerequisite(this, PostMovementTick);
    PostMovementTick.RegisterTickFunction(owner->GetLevel());
    PostMovementTick.SetTickFunctionEnable(true);

    bIsVisualFrameOwned = true;
    UpdateSegmentVisualTransform(*visualMesh);
}

void UKMSegmentMoverComponent::UnbindSegmentVisualTick()
{
    if (USkeletalMeshComponent* mesh = SegmentVisualMesh.Get())
    {
        mesh->PrimaryComponentTick.RemovePrerequisite(this, PostMovementTick);
        if (bIsVisualFrameOwned == true)
        {
            mesh->SetAbsolute(mesh->IsUsingAbsoluteLocation(), bWasVisualAbsoluteRotation, mesh->IsUsingAbsoluteScale());
            mesh->SetRelativeLocationAndRotation(SegmentVisualOriginalRelative.GetLocation(),
                SegmentVisualOriginalRelative.GetRotation());
        }
    }

    PostMovementTick.RemovePrerequisite(this, PrimaryComponentTick);
    if (UObject* tickOwner = ApplyStateTickOwner.Get())
    {
        if (ApplyStateTick != nullptr)
        {
            PostMovementTick.RemovePrerequisite(tickOwner, *ApplyStateTick);
        }
    }
    if (PostMovementTick.IsTickFunctionRegistered() == true)
    {
        PostMovementTick.UnRegisterTickFunction();
    }
    PostMovementTick.Target.Reset();
    SegmentVisualMesh.Reset();
    ApplyStateTickOwner.Reset();
    ApplyStateTick = nullptr;
    bIsVisualFrameOwned = false;
    bHasAttemptedVisualTickBinding = false;
    SegmentVisualPoseFrame = 0;
}

void UKMSegmentMoverComponent::UpdateSegmentVisualTransform(USkeletalMeshComponent& mesh)
{
    const FVector position = GetSurfaceRootPosition() + SegmentVisualWorldOffset;
    if (mesh.IsUsingAbsoluteRotation() == false)
    {
        mesh.SetAbsolute(mesh.IsUsingAbsoluteLocation(), true, mesh.IsUsingAbsoluteScale());
    }
    if (mesh.GetComponentLocation().Equals(position, 0.001) == false
        || mesh.GetComponentQuat().Equals(SegmentVisualWorldRotation, 0.000001) == false)
    {
        mesh.SetWorldLocationAndRotation(position, SegmentVisualWorldRotation, false, nullptr, ETeleportType::None);
    }
}

void UKMSegmentMoverComponent::TickSegmentVisualPose(float deltaTime)
{
    if (SegmentVisualPoseFrame == GFrameCounter)
    {
        return;
    }

    UpdateVisualPath(deltaTime);
    if (USkeletalMeshComponent* mesh = SegmentVisualMesh.Get())
    {
        UpdateSegmentVisualTransform(*mesh);
    }
    SegmentVisualPoseFrame = GFrameCounter;
    DrawHeadPath();
}

void UKMSegmentMoverComponent::EndPlay(const EEndPlayReason::Type endPlayReason)
{
    UnbindSegmentVisualTick();
    Super::EndPlay(endPlayReason);
}

void UKMSegmentMoverComponent::OnUnregister()
{
    UnbindSegmentVisualTick();
    Super::OnUnregister();
}

void UKMSegmentMoverComponent::BeginPlay()
{
    Super::BeginPlay();
    BindSegmentVisualTick();
    if (!PostMovementTick.IsTickFunctionRegistered())
    {
        bHasAttemptedVisualTickBinding = false;
    }
    switch (AutoModeOnBeginPlay)
    {
    case EKMSegmentAutoMode::PlayerChase:
        StartPlayerChase();
        break;

    case EKMSegmentAutoMode::Wander:
        StartWander();
        break;

    case EKMSegmentAutoMode::AutoTest:
        StartAutoTest();
        break;

    case EKMSegmentAutoMode::WanderAndChase:
        StartWanderAndChase();
        break;

    case EKMSegmentAutoMode::None:
    default:
        break;
    }
}

void UKMSegmentMoverComponent::StartAutoTest()
{
    StopSegmentMovement();
    TrackingMode = EKMSegmentAutoMode::AutoTest;
    TestElapsedTime = 0.0;
    TargetDirection = GetSurfaceRootForward();
    InputMode = EInputMode::Direction;
}

void UKMSegmentMoverComponent::StartWander()
{
    const FVector forward = CurrentDirection.GetSafeNormal(UE_SMALL_NUMBER, GetSurfaceRootForward());
    StopSegmentMovement();
    TrackingMode = EKMSegmentAutoMode::Wander;
    InputMode = EInputMode::Direction;
    TargetDirection = forward;
    WanderDistanceRemaining = 0.0;
    ProgressRoot = GetSurfaceRootPosition();
    ProgressElapsed = 0.0;
}

void UKMSegmentMoverComponent::StartPlayerChase()
{
    StopSegmentMovement();
    TrackingMode = EKMSegmentAutoMode::PlayerChase;
}

void UKMSegmentMoverComponent::StartWanderAndChase()
{
    EnterWanderAndChasePhase(false);
}

double UKMSegmentMoverComponent::GetRandomWanderDuration() const
{
    const double minTime = FMath::Max(0.1, FMath::Min(WanderDurationRange.X, WanderDurationRange.Y));
    const double maxTime = FMath::Max(minTime, FMath::Max(WanderDurationRange.X, WanderDurationRange.Y));
    return FMath::FRandRange(static_cast<float>(minTime), static_cast<float>(maxTime));
}

void UKMSegmentMoverComponent::EnterWanderAndChasePhase(bool bChase)
{
    if (bChase)
    {
        StartPlayerChase();
        WanderAndChaseTimeRemaining = FMath::Max(0.1f, MaxChaseDuration);
    }
    else
    {
        StartWander();
        WanderAndChaseTimeRemaining = GetRandomWanderDuration();
    }
    bIsWanderAndChaseActive = true;
}

void UKMSegmentMoverComponent::UpdateWanderAndChase(float deltaTime)
{
    if (!bIsWanderAndChaseActive)
    {
        return;
    }

    WanderAndChaseTimeRemaining -= FMath::Max(0.0f, deltaTime);
    if (WanderAndChaseTimeRemaining > 0.0)
    {
        return;
    }

    if (TrackingMode == EKMSegmentAutoMode::PlayerChase)
    {
        EnterWanderAndChasePhase(false);
        return;
    }

    if (IsFalling())
    {
        return;
    }

    const APawn* player = UGameplayStatics::GetPlayerPawn(this, 0);
    if (!IsValid(player) || player == GetOwner())
    {
        WanderAndChaseTimeRemaining = GetRandomWanderDuration();
        return;
    }

    const FVector target = player->GetActorLocation();
    const FVector reference = GetTargetReference();
    const double stopDistance = FMath::Max(0.0, static_cast<double>(StopDistance));
    if (FVector::Dist2D(reference, target) <= stopDistance && FMath::Abs(reference.Z - target.Z) <= GetTargetHeightTolerance())
    {
        WanderAndChaseTimeRemaining = GetRandomWanderDuration();
        return;
    }

    EnterWanderAndChasePhase(true);
}

void UKMSegmentMoverComponent::MoveToLocation(const FVector& targetLocation)
{
    if (bIsWanderAndChaseActive)
    {
        StopSegmentMovement();
    }
    else if (InputMode != EInputMode::Location || TrackingMode == EKMSegmentAutoMode::PlayerChase)
    {
        ClearRoute();
    }
    TrackingMode = EKMSegmentAutoMode::None;
    TargetLocation = targetLocation;
    InputMode = EInputMode::Location;
}

void UKMSegmentMoverComponent::MoveToDirection(const FVector& targetDirection)
{
    StopSegmentMovement();
    TargetDirection = targetDirection.GetSafeNormal();
    InputMode = TargetDirection.IsNearlyZero() == true ? EInputMode::Stopped : EInputMode::Direction;
}

void UKMSegmentMoverComponent::PauseMovement()
{
    CachedInput = FVector::ZeroVector;
    InputMode = EInputMode::Stopped;
    ClearRoute();
}

void UKMSegmentMoverComponent::StopSegmentMovement()
{
    TrackingMode = EKMSegmentAutoMode::None;
    bIsWanderAndChaseActive = false;
    WanderAndChaseTimeRemaining = 0.0;
    bIsChaseIdle = false;
    bHasGroundedTarget = false;
    WanderRejectedDirections.Reset();
    bIsWanderRecovering = false;
    SurfaceProbeRemaining = 0.0;
    SurfaceRecoveryHeading = FVector::ZeroVector;
    bWasSurfaceTravelStalled = false;
    ChasePawn.Reset();
    PauseMovement();
}

void UKMSegmentMoverComponent::ReleaseSegmentInput()
{
    StopSegmentMovement();
    InputMode = EInputMode::Inherited;
}

FVector UKMSegmentMoverComponent::ConsumeInputVector() const
{
    return InputMode == EInputMode::Inherited ? Super::ConsumeInputVector() : CachedInput;
}

FVector UKMSegmentMoverComponent::GetSegmentMoveDirection() const
{
    return CachedInput.GetSafeNormal();
}

bool UKMSegmentMoverComponent::IsSurfaceMovementActive() const
{

    return GetActiveMode_Mutable<UKMSegmentSurfaceMovementMode>(false)!=nullptr;
}

FVector UKMSegmentMoverComponent::GetSurfaceRootPosition() const
{
    return GetCapsuleSurfaceDebugTransform().GetLocation();
}

FVector UKMSegmentMoverComponent::GetSurfaceRootForward() const
{
    return GetCapsuleSurfaceDebugTransform().GetRotation().GetAxisX();
}

FVector UKMSegmentMoverComponent::GetSegmentSurfaceNormal() const
{
    const USceneComponent* updated = GetUpdatedComponent();
    return IsSurfaceMovementActive() == true && updated != nullptr ? updated->GetUpVector() : FVector::UpVector;
}

FTransform UKMSegmentMoverComponent::GetCapsuleSurfaceDebugTransform() const
{
    if (const USceneComponent* updated = GetUpdatedComponent())
    {
        return updated->GetComponentTransform();
    }
    const AActor* owner = GetOwner();
    return owner != nullptr ? owner->GetActorTransform() : FTransform::Identity;
}

bool UKMSegmentMoverComponent::IsChaseTargetGrounded(const APawn& player) const
{
    if (const UCharacterMoverComponent* mover = player.FindComponentByClass<UCharacterMoverComponent>())
    {
        return mover->IsOnGround() == true && mover->IsFalling() == false;
    }

    if (const UCharacterMovementComponent* movement = player.FindComponentByClass<UCharacterMovementComponent>())
    {
        return movement->IsMovingOnGround() == true && movement->IsFalling() == false;
    }

    const UCapsuleComponent* capsule = FindCapsule(player);
    if (capsule == nullptr)
    {
        return FMath::Abs(player.GetVelocity().Z) <= SubstepDistance + Skin;
    }

    FVector floor;
    const FSegmentCollisionQuery query(*capsule, GetOwner());
    return query.TraceFloor(capsule->GetComponentLocation(), Skin * 2.0,
        capsule->GetScaledCapsuleHalfHeight() + Skin * 2.0 + SubstepDistance, floor, false);
}

bool UKMSegmentMoverComponent::ProjectAirborneChaseTargetHeight(const APawn& player,
    const FVector& playerLocation, double& outHeight) const
{
    const UCapsuleComponent* capsule = FindCapsule(player);
    if (capsule == nullptr)
    {
        return false;
    }
    const double halfHeight = capsule->GetScaledCapsuleHalfHeight();
    const double centerOffset = capsule->GetComponentLocation().Z - playerLocation.Z;
    const double footHeight = capsule->GetComponentLocation().Z - halfHeight;
    const FVector probe(playerLocation.X, playerLocation.Y, footHeight);
    FVector floor;
    const FSegmentCollisionQuery query(*capsule, GetOwner());
    if (query.TraceFloor(probe, SubstepDistance + Skin * 2.0, AirProjectionDepth, floor) == false
        || floor.Z > footHeight + SubstepDistance + Skin)
    {
        return false;
    }
    outHeight = floor.Z + halfHeight - centerOffset + Skin;
    return true;
}

double UKMSegmentMoverComponent::GetWalkingSpeed() const
{
    const UCommonLegacyMovementSettings* settings = FindSharedSettings_Mutable<UCommonLegacyMovementSettings>();
    return settings != nullptr ? FMath::Max(1.0, static_cast<double>(settings->MaxSpeed)) : 300.0;
}

double UKMSegmentMoverComponent::GetWalkingStepHeight() const
{
    const UCommonLegacyMovementSettings* settings = FindSharedSettings_Mutable<UCommonLegacyMovementSettings>();
    return settings != nullptr ? FMath::Max(1.0, static_cast<double>(settings->MaxStepHeight)) : 35.0;
}

double UKMSegmentMoverComponent::GetRouteSampleDistance() const
{
    if (const UCapsuleComponent* capsule = Cast<UCapsuleComponent>(GetUpdatedComponent()))
    {
        return FMath::Max(SubstepDistance, static_cast<double>(capsule->GetScaledCapsuleRadius()) * 0.5);
    }
    return GetWalkingStepHeight();
}

double UKMSegmentMoverComponent::GetRouteLookAhead() const
{
    return GetRouteSampleDistance() * 2.0 + SubstepDistance;
}

double UKMSegmentMoverComponent::GetArrivalDistance() const
{
    return TrackingMode == EKMSegmentAutoMode::PlayerChase ? FMath::Max(0.0, static_cast<double>(StopDistance)) : 30.0;
}

double UKMSegmentMoverComponent::GetTargetHeightTolerance() const
{
    const UCapsuleComponent* capsule = Cast<UCapsuleComponent>(GetUpdatedComponent());
    return capsule != nullptr
        ? static_cast<double>(capsule->GetScaledCapsuleHalfHeight()) + GetWalkingStepHeight() * 0.5
        : GetArrivalDistance() + GetWalkingStepHeight();
}

bool UKMSegmentMoverComponent::IsWithinTargetRange(const FVector& reference, double distance, double height) const
{
    return FVector::Dist2D(reference, TargetLocation) <= distance && FMath::Abs(reference.Z - TargetLocation.Z) <= height;
}

FVector UKMSegmentMoverComponent::GetTargetReference() const
{
    return HasHeadPath() == true ? HeadWorldPosition : GetSurfaceRootPosition();
}

bool UKMSegmentMoverComponent::HasArrived() const
{
    if (IsFalling() == true || GetSegmentSurfaceNormal().Z < 0.75)
    {
        return false;
    }
    const FVector root = GetSurfaceRootPosition();
    const FVector reference = GetTargetReference();
    if (IsWithinTargetRange(reference, GetArrivalDistance(), GetTargetHeightTolerance()) == false)
    {
        return false;
    }

    return HasClearTargetSight(reference, root);
}

bool UKMSegmentMoverComponent::HasClearTargetSight(const FVector& a, const FVector& b) const
{
    const UPrimitiveComponent* primitive = Cast<UPrimitiveComponent>(GetUpdatedComponent());
    return primitive != nullptr && FSegmentCollisionQuery(*primitive, ChasePawn.Get()).HasClearSight(a, b, TargetLocation);
}

void UKMSegmentMoverComponent::UpdatePlayerChase()
{
    APawn* player = UGameplayStatics::GetPlayerPawn(this, 0);
    if (!IsValid(player) || player == GetOwner())
    {
        if (bIsWanderAndChaseActive)
        {
            EnterWanderAndChasePhase(false);
        }
        else
        {
            PauseMovement();
            bHasGroundedTarget = false;
        }
        return;
    }
    if (ChasePawn.Get() != player)
    {
        ChasePawn = player;
#if !UE_BUILD_SHIPPING
        // UE_LOG(LogTemp, Log, TEXT("[SegmentV5_12] Chase target: %s -> %s"), *GetNameSafe(GetOwner()), *GetNameSafe(player));
#endif
        bHasGroundedTarget = false;
        bIsChaseIdle = false;
        ClearRoute();
    }

    const FVector rawTarget = player->GetActorLocation();
    if (IsChaseTargetGrounded(*player) == true)
    {
        GroundedTargetZ = rawTarget.Z;
        bHasGroundedTarget = true;
    }
    else if (bHasGroundedTarget == false)
    {
        if (ProjectAirborneChaseTargetHeight(*player, rawTarget, GroundedTargetZ) == false)
        {
            PauseMovement();
            return;
        }
        bHasGroundedTarget = true;
    }

    TargetLocation = FVector(rawTarget.X, rawTarget.Y, GroundedTargetZ);
    if (bIsChaseIdle == true)
    {
        const FVector reference = GetTargetReference();
        const double resume = FMath::Max(GetArrivalDistance() + 1.0, static_cast<double>(ResumeDistance));
        if (IsWithinTargetRange(reference, resume, GetTargetHeightTolerance() + GetWalkingStepHeight() * 0.5) == true
            && GetSegmentSurfaceNormal().Z >= 0.75)
        {
            return;
        }
        bIsChaseIdle = false;
    }
    InputMode = EInputMode::Location;
}

void UKMSegmentMoverComponent::ClearRoute(bool bResetPlanning)
{
    RoutePoints.Reset();
    RouteIndex = INDEX_NONE;
    if (bResetPlanning == true)
    {
        RouteQueryRemaining = 0.0;
        bIsRouteDirty = true;
        DirectTime = -1.0;
        NavigationTime = -1.0;
    }
}

bool UKMSegmentMoverComponent::IsUsingNavigationRoute() const
{
    return InputMode == EInputMode::Location && IsSurfaceMovementActive() == false
        && RoutePoints.IsValidIndex(RouteIndex);
}

bool UKMSegmentMoverComponent::ShouldAllowSurfaceEntryForTarget(const FVector& heading) const
{
    if (InputMode != EInputMode::Location)
    {
        return InputMode != EInputMode::Stopped;
    }
    if (IsUsingNavigationRoute() == true)
    {
        return false;
    }
    const FVector goalDirection = (TargetLocation - GetSurfaceRootPosition()).GetSafeNormal2D();
    return goalDirection.IsNearlyZero() == true
        || FVector::DotProduct(goalDirection, heading.GetSafeNormal2D()) >= 0.25;
}

FVector UKMSegmentMoverComponent::GetTargetRouteSteeringLocation() const
{
    return IsUsingNavigationRoute() == true ? RoutePoints[RouteIndex] : TargetLocation;
}

bool UKMSegmentMoverComponent::TraceFloor(const FVector& point, double up, double down, FVector& outFloor) const
{
    const UPrimitiveComponent* primitive = Cast<UPrimitiveComponent>(GetUpdatedComponent());
    return primitive != nullptr && FSegmentCollisionQuery(*primitive, ChasePawn.Get()).TraceFloor(point, up, down, outFloor);
}

bool UKMSegmentMoverComponent::SampleFloorProfile(const FVector& from, const FVector& to,
    double up, double down, double maxDeviation, TArray<FVector>* outPoints) const
{
    const UPrimitiveComponent* primitive = Cast<UPrimitiveComponent>(GetUpdatedComponent());
    if (primitive == nullptr)
    {
        return false;
    }
    const FSegmentCollisionQuery query(*primitive, ChasePawn.Get());
    const int32 samples = FMath::Clamp(FMath::CeilToInt(FVector::Dist2D(from, to) / GetRouteSampleDistance()),
        1, MaxRouteSamples);
    if (outPoints != nullptr)
    {
        outPoints->Reset(samples + 1);
        outPoints->Add(from);
    }
    const int32 lastSample = outPoints == nullptr ? samples : samples - 1;
    for (int32 index = 1; index <= lastSample; ++index)
    {
        const FVector point = FMath::Lerp(from, to, static_cast<double>(index) / samples);
        FVector floor;
        if (query.TraceFloor(point, up, down, floor) == false || FMath::Abs(floor.Z - point.Z) > maxDeviation)
        {
            return false;
        }
        if (outPoints != nullptr)
        {
            outPoints->Add(floor);
        }
    }
    if (outPoints != nullptr)
    {
        outPoints->Add(to);
    }
    return true;
}

bool UKMSegmentMoverComponent::CanWalkBetween(const FVector& from, const FVector& to) const
{
    const UCapsuleComponent* capsule = Cast<UCapsuleComponent>(GetUpdatedComponent());
    if (capsule == nullptr)
    {
        return false;
    }
    const FVector lift = FVector::UpVector * (capsule->GetScaledCapsuleHalfHeight() + Skin * 2.0);
    const FCollisionShape shape = FCollisionShape::MakeCapsule(capsule->GetScaledCapsuleRadius(),
        capsule->GetScaledCapsuleHalfHeight());
    const double stepHeight = GetWalkingStepHeight();
    FHitResult hit;
    return FKMSegmentCollisionQuery(*capsule, ChasePawn.Get()).SweepBlockedRaw(from + lift, to + lift, FQuat::Identity, shape, hit) == false
        && SampleFloorProfile(from, to, stepHeight + SubstepDistance, stepHeight + SubstepDistance * 2.0, stepHeight);
}

bool UKMSegmentMoverComponent::FindNavigationRoute(const FVector& startFloor, const FVector& goalFloor,
    TArray<FVector>& outPoints) const
{
    outPoints.Reset();
    UWorld* world = GetWorld();
    const UCapsuleComponent* capsule = Cast<UCapsuleComponent>(GetUpdatedComponent());
    if (world == nullptr || capsule == nullptr || GetOwner() == nullptr)
    {
        return false;
    }
    UNavigationSystemV1* navigation = FNavigationSystem::GetCurrent<UNavigationSystemV1>(world);
    if (navigation == nullptr)
    {
        return false;
    }
    FNavAgentProperties agent;
    agent.AgentRadius = capsule->GetScaledCapsuleRadius();
    agent.AgentHeight = capsule->GetScaledCapsuleHalfHeight() * 2.0f;
    const ANavigationData* navData = navigation->GetNavDataForProps(agent);
    if (navData == nullptr || navData->GetConfig().AgentRadius + 1.0f < agent.AgentRadius
        || navData->GetConfig().AgentHeight + 1.0f < agent.AgentHeight)
    {
        return false;
    }

    FNavLocation start;
    FNavLocation goal;
    const double extent = FMath::Max(static_cast<double>(agent.AgentRadius), static_cast<double>(navData->GetConfig().AgentRadius)) * 2.0;
    const double stepHeight = GetWalkingStepHeight();
    const double verticalExtent = stepHeight + capsule->GetScaledCapsuleRadius() * 0.5;
    const FVector queryExtent(extent, extent, verticalExtent);
    if (navigation->ProjectPointToNavigation(startFloor, start, queryExtent, navData) == false
        || navigation->ProjectPointToNavigation(goalFloor, goal, queryExtent, navData) == false
        || FMath::Abs(start.Location.Z - startFloor.Z) > stepHeight + SubstepDistance
        || FMath::Abs(goal.Location.Z - goalFloor.Z) > stepHeight + SubstepDistance
        || CanWalkBetween(startFloor, start.Location) == false)
    {
        return false;
    }

    const bool bCanReachGoal = CanWalkBetween(goal.Location, goalFloor);
    const double headLead = FMath::Abs(HeadLocalOffset.X);
    if (bCanReachGoal == false)
    {
        const FVector direction = (goalFloor - goal.Location).GetSafeNormal2D();
        const double gap = FVector::Dist2D(goal.Location, goalFloor);
        if (gap > GetArrivalDistance() + headLead)
        {
            return false;
        }
        const FVector reference = goal.Location + FVector::UpVector * capsule->GetScaledCapsuleHalfHeight();
        const FVector head = reference + direction * FMath::Min(gap, headLead);
        if (HasClearTargetSight(reference, head) == false)
        {
            return false;
        }
    }

    FPathFindingQuery query(GetOwner(), *navData, start.Location, goal.Location);
    const FPathFindingResult result = navigation->FindPathSync(agent, query);
    if (result.IsSuccessful() == false || result.Path.IsValid() == false || result.Path->IsPartial() == true)
    {
        return false;
    }

    outPoints.Add(startFloor);
    const auto AddPoint = [&](const FVector& point)
    {
        if (FVector::DistSquared(outPoints.Last(), point) > FMath::Square(Skin * 2.0))
        {
            outPoints.Add(point);
        }
    };
    AddPoint(start.Location);
    for (const FNavPathPoint& point : result.Path->GetPathPoints())
    {
        AddPoint(point.Location);
    }
    AddPoint(goal.Location);
    if (bCanReachGoal == true)
    {
        AddPoint(goalFloor);
    }
    return outPoints.Num() >= 2;
}

double UKMSegmentMoverComponent::EstimateRouteTime(TConstArrayView<FVector> points,
    const UKMSegmentSurfaceMovementMode* surfaceMode) const
{
    const double walkingSpeed = GetWalkingSpeed();
    const double stepHeight = GetWalkingStepHeight();
    const double surfaceSpeed = surfaceMode != nullptr ? FMath::Max(1.0, static_cast<double>(surfaceMode->MaxMoveSpeed)) : walkingSpeed;
    double seconds = 0.0;
    bool bRequiresSurface = false;
    FVector forward = CurrentDirection.GetSafeNormal2D();
    for (int32 index = 1; index < points.Num(); ++index)
    {
        const FVector delta = points[index] - points[index - 1];
        const double rise = FMath::Abs(delta.Z);
        if (surfaceMode != nullptr && rise > stepHeight)
        {
            if (rise > MaxClimbHeight)
            {
                return -1.0;
            }
            bRequiresSurface = true;
            seconds += delta.Size2D() / walkingSpeed + rise / surfaceSpeed
                + surfaceSpeed / FMath::Max(1.0, static_cast<double>(surfaceMode->Acceleration));
        }
        else
        {
            seconds += delta.Size() / walkingSpeed;
        }
        if (surfaceMode == nullptr)
        {
            const FVector heading = delta.GetSafeNormal2D();
            if (heading.IsNearlyZero() == false)
            {
                if (forward.IsNearlyZero() == false)
                {
                    seconds += FMath::RadiansToDegrees(FMath::Acos(FMath::Clamp(
                        FVector::DotProduct(forward, heading), -1.0, 1.0))) / FMath::Max(1.0, static_cast<double>(TurnSpeed));
                }
                forward = heading;
            }
        }
    }
    return surfaceMode != nullptr && bRequiresSurface == false ? -1.0 : seconds;
}

double UKMSegmentMoverComponent::EstimateDirectTime(const FVector& startFloor, const FVector& goalFloor) const
{
    const UKMSegmentSurfaceMovementMode* mode = FindMode_Mutable<UKMSegmentSurfaceMovementMode>(false);
    TArray<FVector> profile;
    if (mode == nullptr || Cast<UCapsuleComponent>(GetUpdatedComponent()) == nullptr
        || FVector::Dist2D(startFloor, goalFloor) < Skin * 2.0
        || SampleFloorProfile(startFloor, goalFloor, MaxClimbHeight, MaxClimbHeight,
            TNumericLimits<double>::Max(), &profile) == false)
    {
        return -1.0;
    }
    return EstimateRouteTime(profile, mode);
}

void UKMSegmentMoverComponent::AdvanceRoute()
{
    if (IsUsingNavigationRoute() == false)
    {
        return;
    }
    const FVector root = GetSurfaceRootPosition();
    const UCapsuleComponent* capsule = Cast<UCapsuleComponent>(GetUpdatedComponent());
    if (capsule == nullptr)
    {
        ClearRoute();
        return;
    }
    const FVector floor = root - FVector::UpVector * capsule->GetScaledCapsuleHalfHeight();
    const double stepHeight = GetWalkingStepHeight();
    while (RoutePoints.IsValidIndex(RouteIndex)
        && FVector::Dist2D(floor, RoutePoints[RouteIndex]) <= GetRouteSampleDistance()
        && FMath::Abs(floor.Z - RoutePoints[RouteIndex].Z) <= stepHeight + SubstepDistance)
    {
        ++RouteIndex;
    }
    if (RoutePoints.IsValidIndex(RouteIndex) == false)
    {
        ClearRoute();
        return;
    }

    if (RoutePoints.IsValidIndex(RouteIndex + 1)
        && FVector::Dist2D(floor, RoutePoints[RouteIndex + 1]) <= BodyAvoidanceMinimumTurnRadius
        && CanWalkBetween(floor, RoutePoints[RouteIndex + 1]) == true)
    {
        ++RouteIndex;
    }
}

void UKMSegmentMoverComponent::UpdateRoute(float deltaTime)
{
    if (InputMode != EInputMode::Location || IsSurfaceMovementActive() == true || IsFalling() == true)
    {
        if (RoutePoints.IsEmpty() == false)
        {
            ClearRoute();
        }
        return;
    }
    AdvanceRoute();
    RouteQueryRemaining -= FMath::Max(0.0f, deltaTime);
    if (RouteQueryRemaining > 0.0)
    {
        return;
    }
    const bool bGoalMoved = FVector::DistSquared(TargetLocation, PlannedGoal) >= FMath::Square(GetRouteSampleDistance());
    RouteQueryRemaining = RouteQueryInterval;
    const bool bNeedsReplan = bIsRouteDirty == true || bGoalMoved == true || IsUsingNavigationRoute() == false;

    if (bNeedsReplan == true)
    {
        PlannedGoal = TargetLocation;
    }
    bIsRouteDirty = false;
    const UCapsuleComponent* capsule = Cast<UCapsuleComponent>(GetUpdatedComponent());
    if (capsule == nullptr)
    {
        return;
    }
    const FVector root = GetSurfaceRootPosition();
    const double halfHeight = capsule->GetScaledCapsuleHalfHeight();
    FVector startFloor;
    FVector goalFloor;
    if (TraceFloor(root, Skin * 2.0, halfHeight + capsule->GetScaledCapsuleRadius(), startFloor) == false
        || FMath::Abs(startFloor.Z - (root.Z - halfHeight)) > GetWalkingStepHeight() + GetRouteSampleDistance() * 0.5
        || TraceFloor(TargetLocation, Skin * 2.0, MaxClimbHeight, goalFloor) == false)
    {
        return;
    }

    if (CanWalkBetween(startFloor, goalFloor) == true)
    {
        ClearRoute(false);
        DirectTime = FVector::Dist(startFloor, goalFloor) / GetWalkingSpeed();
        NavigationTime = -1.0;
        return;
    }

    if (bNeedsReplan == false)
    {
        return;
    }
    DirectTime = EstimateDirectTime(startFloor, goalFloor);
    TArray<FVector> candidate;
    const bool bFoundNavigation = FindNavigationRoute(startFloor, goalFloor, candidate);
    NavigationTime = bFoundNavigation == true ? EstimateRouteTime(candidate) : -1.0;
    if (bFoundNavigation == true && (DirectTime < 0.0 || NavigationTime + Skin / GetWalkingSpeed() < DirectTime))
    {
        RoutePoints = MoveTemp(candidate);
        RouteIndex = 1;
        AdvanceRoute();
    }
    else if (DirectTime >= 0.0 || bFoundNavigation == true
        || (RoutePoints.IsValidIndex(RouteIndex) == true && CanWalkBetween(startFloor, RoutePoints[RouteIndex]) == false))
    {
        ClearRoute(false);
    }
}

void UKMSegmentMoverComponent::UpdateWander(const FVector& root, const FVector& normal, bool bSurface)
{
    if (IsFalling() == true)
    {
        return;
    }

    const UKMSegmentSurfaceMovementMode* mode = FindMode_Mutable<UKMSegmentSurfaceMovementMode>(false);
    if (mode == nullptr)
    {
        return;
    }
    const bool bStalled = bIsWanderRecovering == true || (bSurface == true && mode->HasTravelStalled() == true);
    const bool bStallStarted = bStalled == true && bWasSurfaceTravelStalled == false;
    bWasSurfaceTravelStalled = bStalled;

    const FVector forward = MakeSurfaceVisualFrame(normal,
        bSurface == true ? GetSurfaceRootForward() : CurrentDirection).GetAxisX();
    if (bStalled == true)
    {
        CornerTravelRemaining = 0.0;
    }
    if (bSurface == true && CornerTravelRemaining > 0.0)
    {
        TargetDirection = forward;
        return;
    }
    const FVector desired = FVector::VectorPlaneProject(TargetDirection, normal).GetSafeNormal();
    const FVector issued = FVector::VectorPlaneProject(CurrentDirection, normal).GetSafeNormal();
    const bool bTurning = desired.IsNearlyZero() == false && FVector::DotProduct(forward, desired) < HistoryNormalDot;
    const bool bRotationFollowing = issued.IsNearlyZero() == false && FVector::DotProduct(forward, issued) >= HistoryNormalDot;
    if ((bStalled == true && bTurning == true && bRotationFollowing == true)
        || (WanderDistanceRemaining > 0.0 && bStallStarted == false && desired.IsNearlyZero() == false))
    {
        return;
    }

    if (bStalled == true && desired.IsNearlyZero() == false)
    {
        const double separationDot = FMath::Cos(UE_PI / WanderDirectionSamples);
        if (WanderRejectedDirections.ContainsByPredicate([&](const FVector& rejected)
            { return FVector::DotProduct(rejected, desired) >= separationDot; }) == false)
        {
            if (WanderRejectedDirections.Num() >= WanderDirectionSamples)
            {
                WanderRejectedDirections.RemoveAt(0);
            }
            WanderRejectedDirections.Add(desired);
        }
    }
    TargetDirection = SelectWanderDirection(*mode, root, normal, forward, bSurface, bStalled);
    if (bIsLoggingTargetRoute == true)
    {
        // UE_LOG(LogTemp, Log, TEXT("[SegmentWander] Root=%s Normal=%s Direction=%s Distance=%.1f Stalled=%d Rejected=%d"),
            // *root.ToCompactString(), *normal.ToCompactString(), *TargetDirection.ToCompactString(),
            // WanderDistanceRemaining, static_cast<int32>(bStalled), WanderRejectedDirections.Num());
    }
}

FVector UKMSegmentMoverComponent::SelectWanderDirection(const UKMSegmentSurfaceMovementMode& mode,
    const FVector& root, const FVector& normal, const FVector& forward, bool bSurface, bool bStalled)
{
    const double lookAhead = GetRouteLookAhead();
    const double minDistance = lookAhead * 2.0;
    const double maxDistance = FMath::Max(minDistance, InitialHistoryLength * 0.5);
    WanderDistanceRemaining = FMath::FRandRange(static_cast<float>(minDistance), static_cast<float>(maxDistance));

    if (bStalled == true)
    {
        const double separationDot = FMath::Cos(UE_PI / WanderDirectionSamples);
        const auto IsUntried = [&](const FVector& candidate)
        {
            return candidate.IsNearlyZero() == false
                && WanderRejectedDirections.ContainsByPredicate([&](const FVector& rejected)
                    { return FVector::DotProduct(rejected, candidate) >= separationDot; }) == false;
        };
        const auto CanTravel = [&](const FVector& candidate)
        {
            return IsTraversableSurfaceRoute(mode.ProbeTravelRoute(GetUpdatedComponent(), candidate,
                static_cast<float>(SubstepDistance))) == true
                || (bSurface == false && mode.ProbeWalkingEntry(GetUpdatedComponent(), candidate) == true);
        };

        FVector retreat = FVector::ZeroVector;
        for (int32 index = SurfacePathHistory.Num() - 1; index >= 0; --index)
        {
            const FKMSegmentPathPoint& point = SurfacePathHistory[index];
            const FVector delta = point.Position - root;
            if (FVector::DotProduct(point.Normal, normal) < 0.98)
            {
                break;
            }
            if (delta.SizeSquared() >= FMath::Square(SubstepDistance))
            {
                retreat = FVector::VectorPlaneProject(delta, normal).GetSafeNormal();
                break;
            }
        }
        WanderDistanceRemaining = lookAhead;
        if (IsUntried(retreat) == true && CanTravel(retreat) == true)
        {
            return retreat;
        }

        const FVector reference = FVector::VectorPlaneProject(TargetDirection, normal).GetSafeNormal(UE_SMALL_NUMBER, forward);
        FVector trial = IsUntried(retreat) == true ? retreat : FVector::ZeroVector;
        for (int32 index = 1; index <= WanderDirectionSamples; ++index)
        {
            const FVector candidate = FQuat(normal, 2.0 * UE_PI * index / WanderDirectionSamples).RotateVector(reference).GetSafeNormal();
            if (IsUntried(candidate) == false)
            {
                continue;
            }
            if (CanTravel(candidate) == true)
            {
                return candidate;
            }
            if (trial.IsNearlyZero() == true)
            {
                trial = candidate;
            }
        }
        if (trial.IsNearlyZero() == false)
        {
            return trial;
        }

        WanderRejectedDirections.Reset();
        WanderRejectedDirections.Add(reference);
        return -reference;
    }

    const double spread = UE_PI * 0.5;
    const double startAngle = FMath::FRandRange(static_cast<float>(-spread), static_cast<float>(spread));
    const FVector randomDirection = FQuat(normal, startAngle).RotateVector(forward).GetSafeNormal();
    const UPrimitiveComponent* primitive = Cast<UPrimitiveComponent>(GetUpdatedComponent());
    if (primitive == nullptr)
    {
        return randomDirection;
    }

    const FKMSegmentCollisionQuery query(*primitive);
    const bool bPreferFeature = FMath::RandBool();
    const float probeDistance = static_cast<float>(lookAhead);
    const double wallReach = FMath::Max(maxDistance, InitialHistoryLength);
    FVector fallback = FVector::ZeroVector;
    for (int32 index = 0; index < WanderDirectionSamples; ++index)
    {
        const FVector candidate = FQuat(normal, 2.0 * UE_PI * index / WanderDirectionSamples).RotateVector(randomDirection).GetSafeNormal();
        const EKMSegmentSurfaceRouteStatus status = mode.ProbeTravelRoute(GetUpdatedComponent(), candidate, probeDistance);
        if (IsTraversableSurfaceRoute(status) == false
            && (bSurface == true || mode.ProbeWalkingEntry(GetUpdatedComponent(), candidate) == false))
        {
            continue;
        }
        if (fallback.IsNearlyZero() == true)
        {
            fallback = candidate;
        }
        if (bPreferFeature == false)
        {
            return candidate;
        }
        if (status == EKMSegmentSurfaceRouteStatus::Corner || status == EKMSegmentSurfaceRouteStatus::Step)
        {
            return candidate;
        }
        if (bSurface == false)
        {
            FHitResult wall;
            if (query.TraceRaw(root, root + candidate * wallReach, wall) == true && wall.bStartPenetrating == false
                && wall.GetComponent() != nullptr && wall.GetComponent()->Mobility != EComponentMobility::Movable
                && FMath::Abs(wall.ImpactNormal.Z) < FloorNormalDot
                && FVector::DotProduct(candidate, wall.ImpactNormal) < -UE_KINDA_SMALL_NUMBER)
            {
                WanderDistanceRemaining = FMath::Max(WanderDistanceRemaining, static_cast<double>(wall.Distance) + lookAhead);
                return candidate;
            }
        }
    }
    if (fallback.IsNearlyZero() == false)
    {
        return fallback;
    }
    return randomDirection;
}

FVector UKMSegmentMoverComponent::ResolveSurfaceHeading(const FVector& desired, const FVector& normal, float deltaTime)
{
    const UKMSegmentSurfaceMovementMode* mode = GetActiveMode_Mutable<UKMSegmentSurfaceMovementMode>(false);
    if (mode == nullptr)
    {
        return desired;
    }

    const bool bTravelStalled = mode->HasTravelStalled();
    const bool bStallStarted = bTravelStalled == true && bWasSurfaceTravelStalled == false;
    bWasSurfaceTravelStalled = bTravelStalled;
    if (CornerTravelRemaining > 0.0)
    {
        if (bStallStarted == true)
        {
            SurfaceProbeRemaining = 0.0;
        }
        return FVector::VectorPlaneProject(GetSurfaceRootForward(), normal).GetSafeNormal(UE_SMALL_NUMBER, desired);
    }

    SurfaceProbeRemaining -= FMath::Max(0.0f, deltaTime);
    const bool bSameSurface = FVector::DotProduct(normal, SurfaceProbeNormal) >= 0.98;
    if (bStallStarted == false && SurfaceProbeRemaining > 0.0
        && bSameSurface == true
        && FVector::DotProduct(desired, SurfaceProbeIntent) >= 0.85)
    {
        return SurfaceRecoveryHeading.GetSafeNormal(UE_SMALL_NUMBER, desired);
    }

    const FVector previous = bSameSurface == true
        ? FVector::VectorPlaneProject(SurfaceRecoveryHeading, normal).GetSafeNormal() : FVector::ZeroVector;
    SurfaceProbeRemaining = SurfaceQueryInterval;
    SurfaceProbeNormal = normal;
    SurfaceProbeIntent = desired;
    SurfaceRecoveryHeading = FVector::ZeroVector;
    const float lookAhead = static_cast<float>(GetRouteLookAhead());
    const auto IsValidRoute = [&](const FVector& direction)
    {
        const EKMSegmentSurfaceRouteStatus status = mode->ProbeTravelRoute(GetUpdatedComponent(), direction, lookAhead);
        return IsTraversableSurfaceRoute(status);
    };
    if (IsValidRoute(desired) == true)
    {
        return desired;
    }

    const double maxAngle = FMath::DegreesToRadians(FMath::Clamp(static_cast<double>(mode->MaxSurfaceTurnAngle), 1.0, 120.0));
    constexpr int32 samplesPerSide = 4;
    const double angleStep = maxAngle / samplesPerSide;
    const double previousAngle = FMath::Acos(FMath::Clamp(FVector::DotProduct(desired, previous), -1.0, 1.0));
    const bool bPreviousValid = previous.IsNearlyZero() == false && previousAngle <= maxAngle
        && IsValidRoute(previous) == true;
    const FVector reference = bPreviousValid == true ? previous
        : FVector::VectorPlaneProject(GetSurfaceRootForward(), normal).GetSafeNormal(UE_SMALL_NUMBER, desired);

    const double sign = FVector::DotProduct(normal, FVector::CrossProduct(desired, reference)) < 0.0 ? -1.0 : 1.0;
    const double sides[] = { sign, -sign };
    for (int32 sample = 1; sample <= samplesPerSide; ++sample)
    {
        const double angle = angleStep * sample;
        if (bPreviousValid == true && previousAngle <= angle + angleStep * 0.5)
        {
            SurfaceRecoveryHeading = previous;
            return previous;
        }
        for (double side : sides)
        {
            const FVector candidate = FQuat(normal, angle * side).RotateVector(desired);
            if (IsValidRoute(candidate) == true)
            {
                SurfaceRecoveryHeading = candidate;
                return candidate;
            }
        }
    }
    return desired;
}

void UKMSegmentMoverComponent::UpdateMovement(float deltaTime)
{
    if (InputMode == EInputMode::Inherited || InputMode == EInputMode::Stopped)
    {
        CachedInput = FVector::ZeroVector;
        return;
    }
    const FVector root = GetSurfaceRootPosition();
    const bool bSurface = IsSurfaceMovementActive();
    const FVector normal = GetSegmentSurfaceNormal().GetSafeNormal(UE_SMALL_NUMBER, FVector::UpVector);
    FVector forward = FVector::VectorPlaneProject(
        bSurface == true ? GetSurfaceRootForward() : CurrentDirection, normal).GetSafeNormal();
    if (forward.IsNearlyZero() == true)
    {
        forward = MakeSurfaceVisualFrame(normal, GetSurfaceRootForward()).GetAxisX();
    }
    const FVector request = InputMode == EInputMode::Location
        ? GetTargetRouteSteeringLocation() - root : TargetDirection;
    FVector desired = FVector::VectorPlaneProject(request, normal).GetSafeNormal();

    if (bSurface == true && InputMode == EInputMode::Location && FMath::Abs(normal.Z) < FloorNormalDot)
    {
        const FVector up = FVector::VectorPlaneProject(FVector::UpVector, normal).GetSafeNormal();
        double clearance = 0.0;
        if (const UCapsuleComponent* capsule = Cast<UCapsuleComponent>(GetUpdatedComponent()))
        {
            clearance = capsule->GetScaledCapsuleHalfHeight() + UKMSegmentSurfaceMovementMode::SurfaceSkin;
        }
        if (FVector::DotProduct(TargetLocation - (root - normal * clearance), normal) < -Skin * 2.0)
        {
            desired = up;
        }
        else if (desired.IsNearlyZero() == true)
        {
            desired = request.Z < 0.0 ? -up : up;
        }
    }
    if (bSurface == true && InputMode == EInputMode::Direction && desired.IsNearlyZero() == true
        && FVector::DotProduct(request, normal) < -UE_SMALL_NUMBER)
    {
        desired = forward;
    }
    if (desired.IsNearlyZero() == true)
    {
        CachedInput = FVector::ZeroVector;
        return;
    }
    if (bSurface == true && InputMode == EInputMode::Location)
    {
        desired = ResolveSurfaceHeading(desired, normal, deltaTime);
    }

    const double dot = FMath::Clamp(FVector::DotProduct(forward, desired), -1.0, 1.0);
    const double cross = FVector::DotProduct(normal, FVector::CrossProduct(forward, desired));
    const double angle = dot < 0.0 && FMath::Abs(cross) < UE_SMALL_NUMBER ? UE_PI : FMath::Atan2(cross, dot);
    const double dt = FMath::Max(0.0, static_cast<double>(deltaTime));
    const double turnRate = FMath::DegreesToRadians(FMath::Max(0.0, static_cast<double>(TurnSpeed)));
    const double radius = FMath::Max(1.0, static_cast<double>(BodyAvoidanceMinimumTurnRadius));
    const double limit = (bSurface == true ? turnRate : FMath::Min(turnRate, GetWalkingSpeed() / radius)) * dt;
    CurrentDirection = FQuat(normal, FMath::Clamp(angle, -limit, limit)).RotateVector(forward).GetSafeNormal();
    const double alignment = FMath::Clamp(FVector::DotProduct(CurrentDirection, desired), -1.0, 1.0);
    double scale = bSurface == true ? FMath::Clamp((dot + MinInputScale * 0.5) / (1.0 + MinInputScale * 0.5), MinInputScale, 1.0) : (1.0 + alignment) * 0.5;
    if (bSurface == false && IsUsingNavigationRoute() == true)
    {
        const double remaining = FVector::Dist2D(root, RoutePoints[RouteIndex]);
        scale = FMath::Min(scale, FMath::Clamp(remaining / (GetRouteLookAhead()), MinInputScale, 1.0));
    }
    CachedInput = CurrentDirection * scale;
}

void UKMSegmentMoverComponent::TickComponent(float deltaTime, ELevelTick tickType,
    FActorComponentTickFunction* thisTickFunction)
{
    if (PostMovementTick.IsTickFunctionRegistered() == true && SegmentVisualMesh.IsValid() == false)
    {
        UnbindSegmentVisualTick();
    }
    if (bHasAttemptedVisualTickBinding == false && HasBegunPlay() == true)
    {
        BindSegmentVisualTick();
    }

    if (HasHeadPath() == false)
    {
        InitializeHeadPath();
    }
    UpdateWanderAndChase(deltaTime);
    if (TrackingMode == EKMSegmentAutoMode::PlayerChase)
    {
        UpdatePlayerChase();
    }
    else if (TrackingMode == EKMSegmentAutoMode::AutoTest)
    {
        TestElapsedTime += FMath::Max(0.0f, deltaTime);
        if (TestElapsedTime >= 2.0)
        {
            TestElapsedTime = 0.0;
            TargetDirection = FQuat(GetSegmentSurfaceNormal(), UE_PI * 0.5).RotateVector(
                CurrentDirection.GetSafeNormal(UE_SMALL_NUMBER, GetSurfaceRootForward()));
        }
    }

    const FVector root = GetSurfaceRootPosition();
    const bool bSurface = IsSurfaceMovementActive();
    const FVector normal = GetSegmentSurfaceNormal();
    FVector releaseHeading = FVector::ZeroVector;
    if (bSurface != bWasSurfaceMovementActive)
    {
        ClearRoute();
        CurrentDirection = GetSurfaceRootForward();
        SurfaceProbeRemaining = 0.0;
        SurfaceRecoveryHeading = FVector::ZeroVector;
        CornerTravelRemaining = 0.0;
        if (bSurface == false && TrackingMode == EKMSegmentAutoMode::Wander)
        {
            if (const UKMSegmentSurfaceMovementMode* mode = FindMode_Mutable<UKMSegmentSurfaceMovementMode>(false))
            {
                releaseHeading = mode->GetReleaseHeading();
            }
        }
        bWasSurfaceMovementActive = bSurface;
        bWasSurfaceTravelStalled = false;
    }
    if (bSurface == true && FVector::DotProduct(normal, LastSurfaceNormal) < 0.9)
    {
        CornerTravelRemaining = GetWalkingStepHeight();
        SurfaceProbeRemaining = 0.0;
    }
    if (TrackingMode == EKMSegmentAutoMode::Wander && FVector::DotProduct(normal, LastSurfaceNormal) < HistoryNormalDot)
    {
        TargetDirection = FQuat::FindBetweenNormals(LastSurfaceNormal, normal).RotateVector(TargetDirection).GetSafeNormal();
    }
    if (releaseHeading.IsNearlyZero() == false)
    {
        TargetDirection = releaseHeading;
        WanderDistanceRemaining = GetRouteLookAhead();
        WanderRejectedDirections.Reset();
        bIsWanderRecovering = false;
        ProgressRoot = root;
        ProgressElapsed = 0.0;
    }
    LastSurfaceNormal = normal;
    if (FVector::DistSquared(root, ProgressRoot) >= FMath::Square(SubstepDistance + Skin * 2.0))
    {
        const double traveled = FVector::Dist(root, ProgressRoot);
        CornerTravelRemaining = FMath::Max(0.0, CornerTravelRemaining - traveled);
        if (TrackingMode == EKMSegmentAutoMode::Wander)
        {
            WanderDistanceRemaining -= traveled;
            WanderRejectedDirections.Reset();
            bIsWanderRecovering = false;
        }
        ProgressRoot = root;
        ProgressElapsed = 0.0;
    }
    else if (InputMode == EInputMode::Location || InputMode == EInputMode::Direction)
    {
        ProgressElapsed += FMath::Max(0.0f, deltaTime);
        if (ProgressElapsed >= RouteQueryInterval * 3.0)
        {
            bIsRouteDirty = true;
            SurfaceProbeRemaining = 0.0;
            CornerTravelRemaining = 0.0;
            ProgressElapsed = 0.0;
            WanderDistanceRemaining = 0.0;
            if (TrackingMode == EKMSegmentAutoMode::Wander)
            {
                bIsWanderRecovering = true;
            }
        }
    }

    if (TrackingMode == EKMSegmentAutoMode::Wander)
    {
        UpdateWander(root, normal, bSurface);
    }

    if (InputMode == EInputMode::Location && HasArrived())
    {
        if (bIsWanderAndChaseActive && TrackingMode == EKMSegmentAutoMode::PlayerChase)
        {
            EnterWanderAndChasePhase(false);
            UpdateWander(root, normal, bSurface);
        }
        else
        {
            bIsChaseIdle = TrackingMode == EKMSegmentAutoMode::PlayerChase;
            PauseMovement();
        }
    }
    UpdateRoute(deltaTime);
    UpdateMovement(deltaTime);
    Super::TickComponent(deltaTime, tickType, thisTickFunction);
    if (PostMovementTick.IsTickFunctionRegistered() == false)
    {
        TickSegmentVisualPose(deltaTime);
    }
    // LogState(deltaTime);
}

FQuat UKMSegmentMoverComponent::MakeSurfaceVisualFrame(const FVector& normal, const FVector& forward) const
{
    const FVector up = normal.GetSafeNormal(UE_SMALL_NUMBER, FVector::UpVector);
    FVector tangent = FVector::VectorPlaneProject(forward, up).GetSafeNormal();
    if (tangent.IsNearlyZero() == true)
    {
        tangent = FVector::VectorPlaneProject(CurrentDirection, up).GetSafeNormal();
    }
    if (tangent.IsNearlyZero() == true)
    {
        const FVector axis = FMath::Abs(up.Z) < 0.9 ? FVector::UpVector : FVector::ForwardVector;
        tangent = FVector::VectorPlaneProject(axis, up).GetSafeNormal();
    }
    return FRotationMatrix::MakeFromXZ(tangent, up).ToQuat().GetNormalized();
}

void UKMSegmentMoverComponent::PushHeadPathPoint(const FVector& position, const FVector& normal)
{
    PushPathPoint(HeadPathHistory, MakePathPoint(position, normal), UE_KINDA_SMALL_NUMBER, HistoryNormalDot);
}

void UKMSegmentMoverComponent::SeedHeadPath(const FVector& root, const FVector& head, const FQuat& frame)
{
    SurfaceVisualFrame = frame;
    PreviousRoot = root;
    HeadWorldPosition = LastPathSample = head;
    HeadPathLiveNormal = frame.GetAxisZ();
    HeadPathHistory.Reset();
    ++HeadPathRevision;
    PushHeadPathPoint(head - frame.GetAxisX() * InitialHistoryLength, HeadPathLiveNormal);
    PushHeadPathPoint(head, HeadPathLiveNormal);
}

void UKMSegmentMoverComponent::UpdateSegmentDimensions(const USkeletalMeshComponent& mesh)
{
    const UCapsuleComponent* capsule = Cast<UCapsuleComponent>(GetUpdatedComponent());
    const double radius = capsule != nullptr ? FMath::Max(1.0, static_cast<double>(capsule->GetScaledCapsuleRadius())) : 80.0;
    const double distance = GetBoneDistance(mesh, HeadBoneName, TailBoneName);
    const double bodyLength = distance >= 0.0 ? FMath::Max(radius * 2.0, distance) : 1400.0;
    InitialHistoryLength = distance >= 0.0
        ? static_cast<float>(FMath::Max(2000.0, bodyLength * 1.5 + radius * 2.0)) : 2000.0f;
    PathSampleDistance = static_cast<float>(FMath::Clamp(bodyLength / 280.0, 3.0, 8.0));
    MaxPathPoints = FMath::Max(2048, FMath::CeilToInt(InitialHistoryLength / PathSampleDistance) * 4);
}

bool UKMSegmentMoverComponent::InitializeHeadPath()
{
    const AActor* owner = GetOwner();
    if (owner == nullptr)
    {
        return false;
    }
    const USkeletalMeshComponent* mesh = SegmentVisualMesh.Get();
    if (mesh == nullptr)
    {
        mesh = FindSegmentMesh(*owner, HeadBoneName);
    }
    if (mesh == nullptr || mesh->DoesSocketExist(HeadBoneName) == false)
    {
        return false;
    }

    UpdateSegmentDimensions(*mesh);
    const FVector root = GetSurfaceRootPosition();
    const FVector head = mesh->GetSocketLocation(HeadBoneName);
    const FVector normal = GetSegmentSurfaceNormal();
    FVector forward = FVector::VectorPlaneProject(head - root, normal).GetSafeNormal();
    if (forward.IsNearlyZero() == true && mesh->DoesSocketExist(NeckBoneName) == true)
    {
        forward = FVector::VectorPlaneProject(head - mesh->GetSocketLocation(NeckBoneName), normal).GetSafeNormal();
    }

    const FQuat frame = MakeSurfaceVisualFrame(normal, forward.IsNearlyZero() == false ? forward : GetSurfaceRootForward());
    HeadLocalOffset = frame.UnrotateVector(head - root);
    CurrentDirection = frame.GetAxisX();
    SeedHeadPath(root, head, frame);
    return true;
}

void UKMSegmentMoverComponent::ResetHeadPath()
{
    HeadPathHistory.Reset();
    ++HeadPathRevision;
    SurfacePathHistory.Reset();
}

void UKMSegmentMoverComponent::AppendHeadPath(const FVector& position, const FVector& normal)
{
    if (position.ContainsNaN() == true || normal.ContainsNaN() == true)
    {
        return;
    }
    const double spacing = FMath::Max(1.0, PathSampleDistance);
    const FVector pending = HeadWorldPosition - LastPathSample;
    const FVector delta = position - HeadWorldPosition;
    const bool bNormalChanged = FVector::DotProduct(normal, HeadPathLiveNormal) < 0.999;
    const bool bCorner = pending.IsNearlyZero() == false && delta.IsNearlyZero() == false
        && FVector::DotProduct(pending.GetSafeNormal(), delta.GetSafeNormal()) < 0.98;
    if (bNormalChanged == true || bCorner == true)
    {
        PushHeadPathPoint(HeadWorldPosition, HeadPathLiveNormal);
        LastPathSample = HeadWorldPosition;
    }
    const FVector start = LastPathSample;
    const double distance = FVector::Dist(start, position);
    const FVector direction = (position - start).GetSafeNormal();
    const int32 samples = FMath::Min(MaxPathPoints, static_cast<int32>(FMath::FloorToInt(distance / spacing)));
    for (int32 index = 1; index <= samples; ++index)
    {
        LastPathSample = start + direction * (index * spacing);
        const double alpha = FMath::Clamp(index * spacing / FMath::Max(1.0, distance), 0.0, 1.0);
        const FVector sampleNormal = FMath::Lerp(HeadPathLiveNormal, normal, alpha)
            .GetSafeNormal(UE_SMALL_NUMBER, normal);
        PushHeadPathPoint(LastPathSample, sampleNormal);
    }
    HeadWorldPosition = position;
    HeadPathLiveNormal = normal;
    if (bNormalChanged == true)
    {
        PushHeadPathPoint(position, normal);
        LastPathSample = position;
    }
    TrimPath(HeadPathHistory, MaxPathPoints);
}

void UKMSegmentMoverComponent::UpdateVisualPath(float deltaTime)
{
    if (HasHeadPath() == false && InitializeHeadPath() == false)
    {
        return;
    }
    const FVector root = GetSurfaceRootPosition();
    const FVector delta = root - PreviousRoot;
    if (root.ContainsNaN() == true)
    {
        return;
    }
    const bool bSurface = IsSurfaceMovementActive();
    const FVector normal = GetSegmentSurfaceNormal();
    const FVector traveledForward = delta.GetSafeNormal2D();
    const FVector forward = bSurface == true ? GetSurfaceRootForward()
        : traveledForward.GetSafeNormal(UE_SMALL_NUMBER, CurrentDirection.GetSafeNormal(UE_SMALL_NUMBER, GetSurfaceRootForward()));
    const FQuat frame = MakeSurfaceVisualFrame(normal, forward);
    const double distance = delta.Size();
    if (distance > 500.0)
    {
        SeedHeadPath(root, root + frame.RotateVector(HeadLocalOffset), frame);
        SurfacePathHistory.Reset();
        ClearRoute();
        return;
    }

    if (distance > UE_SMALL_NUMBER || bSurface == false)
    {
        constexpr double offsetFollowRatio = 0.85;
        const double angle = SurfaceVisualFrame.AngularDistance(frame);
        const double maxAngle = distance / FMath::Max(GetRouteSampleDistance() * 0.75, HeadLocalOffset.Size()) * offsetFollowRatio;
        if (angle > UE_SMALL_NUMBER && maxAngle > UE_SMALL_NUMBER)
        {
            SurfaceVisualFrame = FQuat::Slerp(SurfaceVisualFrame, frame,
                FMath::Clamp(maxAngle / angle, 0.0, 1.0)).GetNormalized();
        }
        else if (angle <= UE_SMALL_NUMBER)
        {
            SurfaceVisualFrame = frame;
        }

        const FVector previousOffset = HeadWorldPosition - PreviousRoot;
        const FVector wantedOffset = SurfaceVisualFrame.RotateVector(HeadLocalOffset);
        const FVector correction = (wantedOffset - previousOffset).GetClampedToMaxSize(distance * offsetFollowRatio);
        FVector next = root + previousOffset + correction;
        if (bSurface == false)
        {
            const double height = root.Z + wantedOffset.Z - HeadWorldPosition.Z;
            const double dt = FMath::Max(0.0, static_cast<double>(deltaTime));
            next.Z = HeadWorldPosition.Z + FMath::Clamp(height, -600.0 * dt, 400.0 * dt);
        }
        AppendHeadPath(next, SurfaceVisualFrame.GetAxisZ());
    }
    PreviousRoot = root;
    RecordSurfacePath();
}

void UKMSegmentMoverComponent::RecordSurfacePath()
{
    const FVector position = GetSurfaceRootPosition();
    const FVector normal = GetSegmentSurfaceNormal();
    if (position.ContainsNaN() == true || normal.ContainsNaN() == true)
    {
        return;
    }
    SurfacePathLivePoint = MakePathPoint(position, normal);
    PushPathPoint(SurfacePathHistory, SurfacePathLivePoint, PathSampleDistance, SurfaceHistoryNormalDot);
    TrimPath(SurfacePathHistory, MaxPathPoints);
}

TArray<FKMSegmentPathPoint> UKMSegmentMoverComponent::GetSurfacePathHistory() const
{
    return CopyPath(SurfacePathHistory, SurfacePathLivePoint, SurfacePathHistory.IsEmpty() == false, SurfaceHistoryNormalDot);
}

TArray<FKMSegmentPathPoint> UKMSegmentMoverComponent::GetHeadPathHistory() const
{
    return CopyPath(HeadPathHistory, MakePathPoint(HeadWorldPosition, HeadPathLiveNormal), HasHeadPath(), HistoryNormalDot);
}

void UKMSegmentMoverComponent::DrawHeadPath() const
{
#if ENABLE_DRAW_DEBUG
    UWorld* world = GetWorld();
    if (DrawPathDebug == false || world == nullptr)
    {
        return;
    }
    const auto DrawPath = [&](const TArray<FKMSegmentPathPoint>& points, const FColor& color)
    {
        for (int32 index = 1; index < points.Num(); ++index)
        {
            DrawDebugLine(world, points[index - 1].Position, points[index].Position, color, false, -1.0f);
            if (index % 8 == 0)
            {
                DrawDebugLine(world, points[index].Position, points[index].Position + points[index].Normal * 35.0,
                    FColor::Green, false, -1.0f);
            }
        }
    };
    DrawPath(HeadPathHistory, FColor::Cyan);
    DrawPath(SurfacePathHistory, FColor::Yellow);
    for (int32 index = 1; index < RoutePoints.Num(); ++index)
    {
        DrawDebugLine(world, RoutePoints[index - 1], RoutePoints[index], FColor::Orange, false, -1.0f, 0, 3.0f);
    }
#endif
}

void UKMSegmentMoverComponent::LogState(float deltaTime)
{
    if (LogMovementDebug == false && bIsLoggingTargetRoute == false && bIsLoggingSurfaceHistory == false)
    {
        return;
    }
    DebugElapsed += FMath::Max(0.0f, deltaTime);
    if (DebugElapsed < 0.25)
    {
        return;
    }
    DebugElapsed = 0.0;
    if (LogMovementDebug == true || bIsLoggingTargetRoute == true)
    {
        // UE_LOG(LogTemp, Log, TEXT("[SegmentV5] Owner=%s Surface=%d Nav=%d WP=%d/%d Direct=%.2f NavTime=%.2f Root=%s Goal=%s Input=%s Speed=%.1f"),
            // *GetNameSafe(GetOwner()), static_cast<int32>(IsSurfaceMovementActive()), static_cast<int32>(IsUsingNavigationRoute()),
            // RouteIndex, RoutePoints.Num(), DirectTime, NavigationTime, *GetSurfaceRootPosition().ToCompactString(),
            // *TargetLocation.ToCompactString(), *CachedInput.ToCompactString(),
            // GetOwner() != nullptr ? GetOwner()->GetVelocity().Size() : 0.0);
    }
    if (bIsLoggingSurfaceHistory == true)
    {
        // UE_LOG(LogTemp, Log, TEXT("[SegmentV5History] Root=%s RootN=%s RootF=%s Head=%s HeadN=%s HeadF=%s Points=%d"),
            // *GetSurfaceRootPosition().ToCompactString(), *GetSegmentSurfaceNormal().ToCompactString(),
            // *GetSurfaceRootForward().ToCompactString(), *HeadWorldPosition.ToCompactString(),
            // *HeadPathLiveNormal.ToCompactString(), *GetHeadWorldDirection().ToCompactString(), HeadPathHistory.Num());
    }
}
