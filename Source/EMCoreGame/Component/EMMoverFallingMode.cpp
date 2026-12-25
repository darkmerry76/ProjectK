#include "EMMoverFallingMode.h"
#include "Components/CapsuleComponent.h"
#include "Components/SphereComponent.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "CollisionQueryParams.h"
#include "CollisionShape.h"
#include "MoverComponent.h"
#include "MoverDataModelTypes.h"
#include "MoverSimulationTypes.h"
#include "DefaultMovementSet/Settings/CommonLegacyMovementSettings.h"
#include "MoveLibrary/AirMovementUtils.h"
#include "MoveLibrary/BasedMovementUtils.h"
#include "MoveLibrary/FloorQueryUtils.h"
#include "MoveLibrary/MovementRecord.h"
#include "MoveLibrary/MovementUtils.h"
#include "HAL/PlatformTime.h"

namespace
{
    constexpr bool bEnableLegacyFallingLogs = false;
    constexpr double ContactDistance = 2.0;
    constexpr int32 DirectionSamples = 8;

    struct FFallingCollisionQuery
    {
        const UPrimitiveComponent& Primitive;
        const UWorld* World;
        const FCollisionQueryParams Params;
        const FCollisionResponseParams Responses;
        FCollisionShape Shape;
        double Radius = 0.0;

        static FCollisionQueryParams MakeParams(const UPrimitiveComponent& primitive)
        {
            FCollisionQueryParams params(SCENE_QUERY_STAT(EMFallingRecovery), false, primitive.GetOwner());
            params.bFindInitialOverlaps = true;
            params.bIgnoreTouches = true;
            params.AddIgnoredComponent(&primitive);
            for (const AActor* actor : primitive.GetMoveIgnoreActors())
            {
                if (actor != nullptr)
                {
                    params.AddIgnoredActor(actor);
                }
            }
            for (const UPrimitiveComponent* component : primitive.GetMoveIgnoreComponents())
            {
                if (component != nullptr)
                {
                    params.AddIgnoredComponent(component);
                }
            }
            return params;
        }

        explicit FFallingCollisionQuery(const UPrimitiveComponent& primitive)
            : Primitive(primitive), World(primitive.GetWorld()), Params(MakeParams(primitive)),
              Responses(primitive.GetCollisionResponseToChannels())
        {
            if (const UCapsuleComponent* capsule = Cast<UCapsuleComponent>(&primitive))
            {
                Radius = capsule->GetScaledCapsuleRadius();
                Shape = FCollisionShape::MakeCapsule(static_cast<float>(Radius), capsule->GetScaledCapsuleHalfHeight());
            }
            else if (const USphereComponent* sphere = Cast<USphereComponent>(&primitive))
            {
                Radius = sphere->GetScaledSphereRadius();
                Shape = FCollisionShape::MakeSphere(static_cast<float>(Radius));
            }
        }

        bool IsValid() const
        {
            return World != nullptr && Radius > UE_KINDA_SMALL_NUMBER;
        }

        bool Sweep(const FVector& start, const FVector& end, FHitResult& hit) const
        {
            hit = FHitResult();
            return World->SweepSingleByChannel(hit, start, end, Primitive.GetComponentQuat(),
                Primitive.GetCollisionObjectType(), Shape, Params, Responses)
                && (hit.bBlockingHit == true || hit.bStartPenetrating == true);
        }

        bool IsOverlapping(const FVector& position) const
        {
            return World->OverlapBlockingTestByChannel(position, Primitive.GetComponentQuat(),
                Primitive.GetCollisionObjectType(), Shape, Params, Responses);
        }

        void SweepMulti(const FVector& start, const FVector& end, TArray<FHitResult>& hits) const
        {
            hits.Reset();
            World->SweepMultiByChannel(hits, start, end, Primitive.GetComponentQuat(),
                Primitive.GetCollisionObjectType(), Shape, Params, Responses);
        }

        void FindPenetrations(const FVector& position, const FVector& probe, TArray<FHitResult>& hits) const
        {
            SweepMulti(position, position + probe * ContactDistance, hits);
            hits.RemoveAll([](const FHitResult& hit)
            {
                return hit.bBlockingHit == false || hit.bStartPenetrating == false;
            });
        }

        double GetClearDistance(const FVector& position, const FVector& direction, double distance) const
        {
            FHitResult hit;
            if (Sweep(position, position + direction * distance, hit) == false)
            {
                return distance;
            }
            return hit.bStartPenetrating == true ? 0.0
                : FMath::Clamp(static_cast<double>(hit.Distance) - ContactDistance, 0.0, distance);
        }
    };

    FFloorCheckSettings MakeFloorSettings(const UCommonLegacyMovementSettings& settings)
    {
        FFloorCheckSettings floorSettings;
        floorSettings.FloorSweepDistance = settings.FloorSweepDistance;
        floorSettings.MaxWalkSlopeCosine = settings.MaxWalkSlopeCosine;
        floorSettings.bUseFlatBaseForFloorChecks = settings.bUseFlatBaseForFloorChecks;
        floorSettings.PerchRadiusThreshold = settings.PerchRadiusThreshold;
        return floorSettings;
    }

    double GetPenetrationDepth(const TArray<FHitResult>& hits)
    {
        double depth = 0.0;
        for (const FHitResult& hit : hits)
        {
            depth += FMath::Max(ContactDistance, static_cast<double>(hit.PenetrationDepth));
        }
        return depth;
    }

    bool FindPenetrationAdjustment(const FFallingCollisionQuery& query, const FVector& gravityDown,
        const TArray<FHitResult>& contacts, FVector& outDelta)
    {
        const FVector position = query.Primitive.GetComponentLocation();
        const double depth = GetPenetrationDepth(contacts);
        const double limit = FMath::Max(ContactDistance, query.Radius);
        FVector combined = FVector::ZeroVector;
        for (int32 pass = 0; pass < contacts.Num() + 1; ++pass)
        {
            for (const FHitResult& hit : contacts)
            {
                const FVector normal = hit.Normal.GetSafeNormal();
                const double required = FMath::Max(0.0, static_cast<double>(hit.PenetrationDepth)) + ContactDistance;
                combined += normal * FMath::Max(0.0, required - FVector::DotProduct(combined, normal));
            }
        }

        bool bFound = false;
        bool bFoundClear = false;
        double bestScore = -1.0;
        const auto Consider = [&](const FVector& value)
        {
            const FVector delta = value.GetClampedToMaxSize(limit);
            if (delta.IsNearlyZero() == true)
            {
                return;
            }

            TArray<FHitResult> pathHits;
            query.SweepMulti(position, position + delta, pathHits);
            for (const FHitResult& hit : pathHits)
            {
                if (hit.bBlockingHit == true && hit.bStartPenetrating == false
                    && hit.Time < 1.0f && FVector::DotProduct(delta, hit.Normal) < -UE_KINDA_SMALL_NUMBER)
                {
                    return;
                }
            }

            const FVector goal = position + delta;
            const bool bClear = query.IsOverlapping(goal) == false;
            double improvement = 0.0;
            if (bClear == false)
            {
                if (contacts.IsEmpty() == true || bFoundClear == true)
                {
                    return;
                }
                TArray<FHitResult> remaining;
                query.FindPenetrations(goal, gravityDown, remaining);
                if (remaining.IsEmpty() == true)
                {
                    return;
                }
                for (const FHitResult& hit : remaining)
                {
                    if (contacts.ContainsByPredicate([&hit](const FHitResult& previous)
                    {
                        return previous.GetComponent() == hit.GetComponent();
                    }) == false)
                    {
                        return;
                    }
                }
                improvement = depth - GetPenetrationDepth(remaining);
                if (improvement <= UE_KINDA_SMALL_NUMBER)
                {
                    return;
                }
            }

            const double score = bClear == true ? limit - delta.Size() : improvement / delta.Size();
            if (bFound == false || (bClear == true && bFoundClear == false)
                || (bClear == bFoundClear && score > bestScore))
            {
                bFound = true;
                bFoundClear = bClear;
                bestScore = score;
                outDelta = delta;
            }
        };

        Consider(combined);
        for (const FHitResult& hit : contacts)
        {
            Consider(hit.Normal.GetSafeNormal()
                * (FMath::Max(0.0, static_cast<double>(hit.PenetrationDepth)) + ContactDistance));
        }
        if (bFoundClear == true)
        {
            return true;
        }

        FVector axis;
        FVector other;
        gravityDown.FindBestAxisVectors(axis, other);
        const double step = FMath::Clamp(FMath::Max(combined.Size(), depth), ContactDistance, limit);
        const double distances[] = {step, FMath::Max(step, limit * 0.5), limit};
        for (double distance : distances)
        {
            Consider(-gravityDown * distance);
            Consider(gravityDown * distance);
            for (int32 index = 0; index < DirectionSamples; ++index)
            {
                const FVector direction = FQuat(gravityDown, 2.0 * UE_PI * index / DirectionSamples).RotateVector(axis);
                Consider(direction * distance);
                Consider((direction - gravityDown).GetSafeNormal() * distance);
                Consider((direction + gravityDown).GetSafeNormal() * distance);
            }
            if (bFoundClear == true)
            {
                break;
            }
        }
        return bFound;
    }

    bool FindRecoveryGoal(const FFallingCollisionQuery& query, const FSimulationTickParams& params,
        const FFloorCheckSettings& floorSettings, const FVector& gravityDown, const FHitResult& contact,
        const TArray<FHitResult>& contacts, FVector& outGoal, FVector& outExitGoal)
    {
        const FVector position = query.Primitive.GetComponentLocation();
        const FVector outward = FVector::VectorPlaneProject(contact.Normal, gravityDown).GetSafeNormal();
        const FVector intent = FVector::VectorPlaneProject(params.ProposedMove.LinearVelocity, gravityDown).GetSafeNormal();
        FVector axis = outward.GetSafeNormal(UE_SMALL_NUMBER, intent);
        if (axis.IsNearlyZero() == true)
        {
            FVector other;
            gravityDown.FindBestAxisVectors(axis, other);
        }

        const double distance = FMath::Max(ContactDistance * 2.0, query.Radius * 2.0);
        double bestScore = -TNumericLimits<double>::Max();
        bool bFound = false;
        const auto Consider = [&](const FVector& value)
        {
            const FVector direction = value.GetSafeNormal();
            if (direction.IsNearlyZero() == true || FVector::DotProduct(direction, gravityDown) < -UE_KINDA_SMALL_NUMBER)
            {
                return;
            }

            const double clearDistance = query.GetClearDistance(position, direction, distance);
            if (clearDistance <= ContactDistance)
            {
                return;
            }

            const FVector goal = position + direction * clearDistance;
            if (query.IsOverlapping(goal) == true)
            {
                return;
            }

            FHitResult nextContact;
            const bool bHit = query.Sweep(goal, goal + gravityDown * query.Radius, nextContact);
            const double drop = bHit == true ? static_cast<double>(nextContact.Distance) : query.Radius;
            FFloorCheckResult floor;
            const bool bCanLand = bHit == true && nextContact.bStartPenetrating == false
                && drop <= static_cast<double>(floorSettings.FloorSweepDistance)
                && UAirMovementUtils::IsValidLandingSpot(params.MovingComps, goal, nextContact, floorSettings, floor);
            double separation = 0.0;
            for (const FHitResult& hit : contacts)
            {
                separation += FVector::DotProduct(goal - position, hit.Normal);
            }
            separation /= FMath::Max(1, contacts.Num());
            const double score = (bCanLand == true ? distance : 0.0) + drop
                + separation + clearDistance + FVector::DotProduct(direction, intent) * ContactDistance;
            if (bFound == false || score > bestScore)
            {
                bFound = true;
                bestScore = score;
                outGoal = goal;
            }
        };

        for (const FHitResult& hit : contacts)
        {
            Consider(FVector::VectorPlaneProject(gravityDown, hit.Normal));
            Consider(FVector::VectorPlaneProject(hit.Normal, gravityDown));
        }
        for (int32 index = 0; index < DirectionSamples; ++index)
        {
            Consider(FQuat(gravityDown, 2.0 * UE_PI * index / DirectionSamples).RotateVector(axis));
        }
        if (bFound == true)
        {
            outExitGoal = outGoal;
            return true;
        }

        const FVector up = -gravityDown;
        FVector combined = up;
        for (int32 pass = 0; pass < contacts.Num() + 1; ++pass)
        {
            for (const FHitResult& hit : contacts)
            {
                const FVector normal = hit.Normal.GetSafeNormal();
                combined += normal * FMath::Max(0.0, UE_KINDA_SMALL_NUMBER - FVector::DotProduct(combined, normal));
            }
        }

        FVector summed = up;
        for (const FHitResult& hit : contacts)
        {
            summed += hit.Normal.GetSafeNormal();
        }

        const auto FindExit = [&](const FVector& liftGoal, FVector& exitGoal)
        {
            bool bExitFound = false;
            double exitScore = -TNumericLimits<double>::Max();
            const auto ConsiderExit = [&](const FVector& value)
            {
                const FVector direction = FVector::VectorPlaneProject(value, gravityDown).GetSafeNormal();
                if (direction.IsNearlyZero() == true)
                {
                    return;
                }

                const double clear = query.GetClearDistance(liftGoal, direction, distance);
                if (clear <= ContactDistance)
                {
                    return;
                }

                const FVector goal = liftGoal + direction * clear;
                const double lateral = FVector::VectorPlaneProject(goal - position, gravityDown).Size();
                if (lateral < query.Radius || query.IsOverlapping(goal) == true)
                {
                    return;
                }

                FHitResult floorHit;
                FFloorCheckResult floor;
                const bool bCanLand = query.Sweep(goal, goal + gravityDown * query.Radius, floorHit)
                    && floorHit.bStartPenetrating == false
                    && floorHit.Distance <= floorSettings.FloorSweepDistance
                    && UAirMovementUtils::IsValidLandingSpot(params.MovingComps, goal, floorHit, floorSettings, floor);
                const double score = lateral + clear + (bCanLand == true ? query.Radius : 0.0)
                    + FVector::DotProduct(direction, intent) * query.Radius;
                if (bExitFound == false || score > exitScore)
                {
                    bExitFound = true;
                    exitScore = score;
                    exitGoal = goal;
                }
            };

            ConsiderExit(intent);
            ConsiderExit(liftGoal - position);
            for (int32 index = 0; index < DirectionSamples; ++index)
            {
                ConsiderExit(FQuat(gravityDown, 2.0 * UE_PI * index / DirectionSamples).RotateVector(axis));
            }
            return bExitFound;
        };

        bool bFoundFallback = false;
        double fallbackScore = -TNumericLimits<double>::Max();
        FVector fallbackGoal = position;
        const auto TryLift = [&](const FVector& value)
        {
            const FVector direction = value.GetSafeNormal();
            if (FVector::DotProduct(direction, up) <= UE_KINDA_SMALL_NUMBER)
            {
                return false;
            }

            const double clear = query.GetClearDistance(position, direction, distance);
            if (clear <= ContactDistance)
            {
                return false;
            }

            const double steps[] = {FMath::Min(clear, query.Radius * 0.5), FMath::Min(clear, query.Radius), clear};
            double lastStep = 0.0;
            for (double step : steps)
            {
                if (step <= lastStep + ContactDistance)
                {
                    continue;
                }
                lastStep = step;

                const FVector goal = position + direction * step;
                if (query.IsOverlapping(goal) == true)
                {
                    continue;
                }

                FVector exitGoal;
                if (FindExit(goal, exitGoal) == true)
                {
                    outGoal = goal;
                    outExitGoal = exitGoal;
                    return true;
                }

                const double lateral = FVector::VectorPlaneProject(goal - position, gravityDown).Size();
                if (lateral >= query.Radius)
                {
                    const double score = lateral - FVector::DotProduct(goal - position, up);
                    if (bFoundFallback == false || score > fallbackScore)
                    {
                        bFoundFallback = true;
                        fallbackScore = score;
                        fallbackGoal = goal;
                    }
                }
            }
            return false;
        };

        if (TryLift(combined) == true || TryLift(summed) == true || TryLift(up) == true)
        {
            return true;
        }
        for (int32 index = 0; index < DirectionSamples; ++index)
        {
            const FVector side = FQuat(gravityDown, 2.0 * UE_PI * index / DirectionSamples).RotateVector(axis);
            if (TryLift(up + side) == true || TryLift(up * 2.0 + side) == true)
            {
                return true;
            }
        }
        if (bFoundFallback == true)
        {
            outGoal = fallbackGoal;
            outExitGoal = fallbackGoal;
        }
        return bFoundFallback;
    }
}

UEMMoverFallingMode::UEMMoverFallingMode(const FObjectInitializer& objectInitializer)
    : Super(objectInitializer)
{
    bSupportsAsync = false;
}

bool UEMMoverFallingMode::TryHandleBlockedContact(const FSimulationTickParams& params,
    FMoverTickEndData& outputState, const FHitResult& contact, const FVector& gravityDown)
{
    static_cast<void>(params);
    static_cast<void>(outputState);
    static_cast<void>(contact);
    static_cast<void>(gravityDown);
    return false;
}

void UEMMoverFallingMode::GenerateMove_Implementation(const FMoverSimContext& simContext,
    const FMoverTickStartData& startState, const FMoverTimeStep& timeStep,
    FProposedMove& outProposedMove) const
{
    Super::GenerateMove_Implementation(simContext, startState, timeStep, outProposedMove);

    const double now = FPlatformTime::Seconds();
    if (bEnableLegacyFallingLogs == false || now < NextGenerateTraceTime)
    {
        return;
    }
    NextGenerateTraceTime = now + 0.5;

    const FMoverDefaultSyncState* sync = startState.SyncState.SyncStateCollection.FindDataByType<FMoverDefaultSyncState>();
    const FCharacterDefaultInputs* inputs = startState.InputCmd.InputCollection.FindDataByType<FCharacterDefaultInputs>();
    const FVector position = sync != nullptr ? sync->GetLocation_WorldSpace() : FVector::ZeroVector;
    const FVector velocity = sync != nullptr ? sync->GetVelocity_WorldSpace() : FVector::ZeroVector;
    const FVector input = inputs != nullptr ? inputs->GetMoveInput_WorldSpace() : FVector::ZeroVector;
    UE_LOG(LogTemp, Warning, TEXT("[EMFallingTrace] V104 Generate Instance=%p Mode=%s StepMs=%.3f GameThread=%d Sync=%d InputData=%d P=%s V=%s Input=%s Proposed=%s"),
        static_cast<const void*>(this), *startState.SyncState.MovementMode.ToString(),
        static_cast<double>(timeStep.StepMs), static_cast<int32>(IsInGameThread()),
        static_cast<int32>(sync != nullptr), static_cast<int32>(inputs != nullptr),
        *position.ToCompactString(), *velocity.ToCompactString(), *input.ToCompactString(),
        *outProposedMove.LinearVelocity.ToCompactString());
}

void UEMMoverFallingMode::StepRecovery(const FSimulationTickParams& params, FMoverTickEndData& outputState,
    const FVector& gravityDown, double maxStep, double deltaTime, bool bTrace)
{
    UPrimitiveComponent* primitive = params.MovingComps.UpdatedPrimitive.Get();
    const FVector position = primitive->GetComponentLocation();
    if (FVector::Dist(position, RecoveryGoal) <= ContactDistance)
    {
        RecoveryGoal = RecoveryExitGoal;
    }

    const FVector delta = (RecoveryGoal - position).GetClampedToMaxSize(maxStep);
    FHitResult moveHit;
    outputState.MovementEndState.NextModeName = NAME_None;
    outputState.MovementEndState.RemainingMs = 0.f;
    outputState.MoveRecord.SetDeltaSeconds(static_cast<float>(deltaTime));

    if (delta.IsNearlyZero() == false)
    {
        UMovementUtils::TrySafeMoveUpdatedComponent(params.MovingComps, delta, primitive->GetComponentQuat(),
            true, moveHit, ETeleportType::None, outputState.MoveRecord);
    }

    const FVector finalPosition = primitive->GetComponentLocation();
    const FVector actualDelta = finalPosition - position;
    const bool bReached = FVector::Dist(finalPosition, RecoveryGoal) <= ContactDistance;
    const bool bContinueExit = bReached == true && RecoveryGoal.Equals(RecoveryExitGoal, ContactDistance) == false;
    const bool bMoved = actualDelta.IsNearlyZero() == false;
    if (bContinueExit == true)
    {
        RecoveryGoal = RecoveryExitGoal;
    }
    bIsRecovering = (bReached == false && bMoved == true) || bContinueExit == true;
    RecoveryLastPosition = finalPosition;

    FMoverDefaultSyncState& sync = outputState.SyncState.SyncStateCollection.FindOrAddMutableDataByType<FMoverDefaultSyncState>();
    FVector velocity = actualDelta / deltaTime;
    if (bIsRecovering == false)
    {
        velocity += gravityDown * FMath::Max(0.0, -FVector::DotProduct(velocity, gravityDown));
    }
    sync.SetTransforms_WorldSpace(finalPosition, primitive->GetComponentRotation(), velocity,
        sync.GetAngularVelocityDegrees_WorldSpace(), nullptr, NAME_None);

    const TCHAR* reason = bContinueExit == true ? TEXT("EscapeLiftReached")
        : bReached == true ? TEXT("EscapeComplete")
        : bMoved == false ? TEXT("EscapeBlocked")
        : FVector::DotProduct(actualDelta, gravityDown) < -UE_KINDA_SMALL_NUMBER
            ? TEXT("EscapeLiftMoving") : TEXT("EscapeMoving");
    LogRecovery(bTrace, reason, params, position, moveHit, RecoveryGoal, 0);
}

void UEMMoverFallingMode::SimulationTick_Implementation(const FSimulationTickParams& params,
    FMoverTickEndData& outputState)
{
    UPrimitiveComponent* primitive = params.MovingComps.UpdatedPrimitive.Get();
    const FVector initialPosition = IsValid(primitive) == true
        ? primitive->GetComponentLocation() : FVector::ZeroVector;

    const double now = FPlatformTime::Seconds();
    const bool bTrace = bEnableLegacyFallingLogs && now >= NextSimulationTraceTime;
    if (bTrace == true)
    {
        NextSimulationTraceTime = now + 0.5;
        const FMoverDefaultSyncState* sync = params.StartState.SyncState.SyncStateCollection.FindDataByType<FMoverDefaultSyncState>();
        const FVector syncPosition = sync != nullptr ? sync->GetLocation_WorldSpace() : FVector::ZeroVector;
        const FVector syncVelocity = sync != nullptr ? sync->GetVelocity_WorldSpace() : FVector::ZeroVector;
        UE_LOG(LogTemp, Warning, TEXT("[EMFallingTrace] V104 Enter Owner=%s Instance=%p Mode=%s StepMs=%.3f GameThread=%d Updated=%s Primitive=%s Sync=%d Root=%s SyncP=%s SyncV=%s Proposed=%s"),
            *GetNameSafe(IsValid(primitive) == true ? primitive->GetOwner() : nullptr), static_cast<const void*>(this),
            *params.StartState.SyncState.MovementMode.ToString(), static_cast<double>(params.TimeStep.StepMs),
            static_cast<int32>(IsInGameThread()), *GetNameSafe(params.MovingComps.UpdatedComponent.Get()),
            *GetNameSafe(primitive), static_cast<int32>(sync != nullptr),
            *initialPosition.ToCompactString(), *syncPosition.ToCompactString(), *syncVelocity.ToCompactString(),
            *params.ProposedMove.LinearVelocity.ToCompactString());
    }

    UMoverComponent* mover = params.MovingComps.MoverComponent.Get();
    const double deltaTime = static_cast<double>(params.TimeStep.StepMs) * 0.001;
    if (bIsRecovering == true)
    {
        if (IsInGameThread() == true && IsValid(primitive) == true && mover != nullptr
            && deltaTime > UE_SMALL_NUMBER && primitive->IsQueryCollisionEnabled() == true
            && initialPosition.Equals(RecoveryLastPosition, ContactDistance) == true)
        {
            const UCommonLegacyMovementSettings* settings = mover->FindSharedSettings_Mutable<UCommonLegacyMovementSettings>();
            const FMoverDefaultSyncState* start = params.StartState.SyncState.SyncStateCollection.FindDataByType<FMoverDefaultSyncState>();
            const FVector gravityDown = mover->GetGravityAcceleration().GetSafeNormal();
            const FFallingCollisionQuery query(*primitive);
            const double maxStep = settings != nullptr ? static_cast<double>(settings->MaxSpeed) * deltaTime : 0.0;
            if (maxStep > UE_KINDA_SMALL_NUMBER && start != nullptr && gravityDown.IsNearlyZero() == false
                && query.IsValid() == true && query.IsOverlapping(initialPosition) == false)
            {
                FMoverDefaultSyncState& sync = outputState.SyncState.SyncStateCollection.FindOrAddMutableDataByType<FMoverDefaultSyncState>();
                sync = *start;
                outputState.SyncState.MovementMode = params.StartState.SyncState.MovementMode;
                StepRecovery(params, outputState, gravityDown, maxStep, deltaTime, bTrace);
                return;
            }
        }
        bIsRecovering = false;
    }

    Super::SimulationTick_Implementation(params, outputState);

    const FName currentMode = params.StartState.SyncState.MovementMode;
    const FName nextMode = outputState.MovementEndState.NextModeName;
    if (bTrace == true)
    {
        const FMoverDefaultSyncState* sync = outputState.SyncState.SyncStateCollection.FindDataByType<FMoverDefaultSyncState>();
        const FVector syncPosition = sync != nullptr ? sync->GetLocation_WorldSpace() : FVector::ZeroVector;
        const FVector syncVelocity = sync != nullptr ? sync->GetVelocity_WorldSpace() : FVector::ZeroVector;
        const FVector root = IsValid(primitive) == true ? primitive->GetComponentLocation() : initialPosition;
        UE_LOG(LogTemp, Warning, TEXT("[EMFallingTrace] V104 Parent Instance=%p SyncMode=%s Next=%s RemainingMs=%.3f Mover=%s Root=%s Delta=%s Sync=%d SyncP=%s SyncV=%s"),
            static_cast<const void*>(this), *outputState.SyncState.MovementMode.ToString(), *nextMode.ToString(),
            static_cast<double>(outputState.MovementEndState.RemainingMs), *GetNameSafe(mover),
            *root.ToCompactString(), *(root - initialPosition).ToCompactString(),
            static_cast<int32>(sync != nullptr), *syncPosition.ToCompactString(), *syncVelocity.ToCompactString());
    }
    if (IsInGameThread() == false || IsValid(primitive) == false || mover == nullptr
        || deltaTime <= UE_SMALL_NUMBER || primitive->IsQueryCollisionEnabled() == false
        || (nextMode.IsNone() == false && nextMode != currentMode))
    {
        bIsRecovering = false;
        const TCHAR* reason = IsInGameThread() == false ? TEXT("NotGameThread")
            : IsValid(primitive) == false ? TEXT("InvalidPrimitive")
            : mover == nullptr ? TEXT("MissingMover")
            : deltaTime <= UE_SMALL_NUMBER ? TEXT("ZeroStepTime")
            : primitive->IsQueryCollisionEnabled() == false ? TEXT("QueryCollisionDisabled")
            : TEXT("ParentTransition");
        LogRecovery(bTrace, reason, params, initialPosition, FHitResult(), initialPosition, 0);
        return;
    }

    const FVector gravity = mover->GetGravityAcceleration();
    const FVector gravityDown = gravity.GetSafeNormal(UE_SMALL_NUMBER, -FVector::UpVector);
    const FVector position = primitive->GetComponentLocation();
    const FVector displacement = position - initialPosition;
    if (displacement.IsNearlyZero() == true
        && static_cast<double>(outputState.MovementEndState.RemainingMs) >= static_cast<double>(params.TimeStep.StepMs) - UE_KINDA_SMALL_NUMBER)
    {
        outputState.MovementEndState.RemainingMs = 0.f;
        outputState.MoveRecord.SetDeltaSeconds(static_cast<float>(deltaTime));
        if (bTrace == true)
        {
            UE_LOG(LogTemp, Warning, TEXT("[EMFallingTrace] V104 ConsumedStalledStep Instance=%p StepMs=%.3f"),
                static_cast<const void*>(this), static_cast<double>(params.TimeStep.StepMs));
        }
    }
    const FVector requestedMove = params.ProposedMove.LinearVelocity * deltaTime;
    const double requestedDrop = FVector::DotProduct(requestedMove, gravityDown);
    const double actualDrop = FVector::DotProduct(displacement, gravityDown);

    FHitResult contact;
    TArray<FHitResult> penetrations;
    const auto Log = [&](const TCHAR* reason, const FVector& goal)
    {
        LogRecovery(bTrace, reason, params, initialPosition, contact, goal, penetrations.Num());
    };

    const FFallingCollisionQuery query(*primitive);
    if (query.IsValid() == false)
    {
        bIsRecovering = false;
        Log(TEXT("UnsupportedCollision"), position);
        return;
    }

    query.FindPenetrations(position, gravityDown, penetrations);
    const bool bPenetrating = penetrations.IsEmpty() == false
        || query.IsOverlapping(position) == true;

    if (bTrace == true)
    {
        UE_LOG(LogTemp, Warning, TEXT("[EMFallingTrace] V104 Collision Instance=%p Gravity=%s Radius=%.2f Channel=%d Query=%d Profile=%s RequestedDrop=%.4f ActualDrop=%.4f Overlap=%d PenCount=%d Recovering=%d"),
            static_cast<const void*>(this), *gravity.ToCompactString(), query.Radius,
            static_cast<int32>(primitive->GetCollisionObjectType()), static_cast<int32>(primitive->GetCollisionEnabled()),
            *primitive->GetCollisionProfileName().ToString(), requestedDrop, actualDrop,
            static_cast<int32>(bPenetrating), penetrations.Num(), static_cast<int32>(bIsRecovering));
        if (bIsLoggingRecovery == true)
        {
            for (const FHitResult& hit : penetrations)
            {
                UE_LOG(LogTemp, Log, TEXT("[EMFallingTrace] V104 Pen Instance=%p Actor=%s Component=%s Depth=%.3f N=%s ImpactN=%s"),
                    static_cast<const void*>(this), *GetNameSafe(hit.GetActor()), *GetNameSafe(hit.GetComponent()),
                    hit.PenetrationDepth, *hit.Normal.ToCompactString(), *hit.ImpactNormal.ToCompactString());
            }
        }
    }

    if (bPenetrating == true)
    {
        bIsRecovering = false;
        for (const FHitResult& hit : penetrations)
        {
            if (contact.bStartPenetrating == false || hit.PenetrationDepth > contact.PenetrationDepth)
            {
                contact = hit;
            }
        }

        FVector adjustment = FVector::ZeroVector;
        if (FindPenetrationAdjustment(query, gravityDown, penetrations, adjustment) == false)
        {
            Log(TEXT("NoPenetrationExit"), position);
            return;
        }

        outputState.MoveRecord.SetDeltaSeconds(static_cast<float>(deltaTime));
        FHitResult moveHit;
        if (contact.bStartPenetrating == true)
        {
            UMovementUtils::TryMoveToResolvePenetration(params.MovingComps, MOVECOMP_NoFlags,
                adjustment, contact, primitive->GetComponentQuat(), outputState.MoveRecord);
        }
        if (primitive->GetComponentLocation().Equals(position, UE_KINDA_SMALL_NUMBER) == true)
        {
            UMovementUtils::TrySafeMoveUpdatedComponent(params.MovingComps, adjustment, primitive->GetComponentQuat(),
                true, moveHit, ETeleportType::None, outputState.MoveRecord);
        }

        const FVector finalPosition = primitive->GetComponentLocation();
        if (finalPosition.Equals(position, UE_KINDA_SMALL_NUMBER) == true)
        {
            Log(TEXT("PenetrationBlocked"), position + adjustment);
            return;
        }

        FMoverDefaultSyncState& sync = outputState.SyncState.SyncStateCollection.FindOrAddMutableDataByType<FMoverDefaultSyncState>();
        FVector velocity = sync.GetVelocity_WorldSpace();
        for (const FHitResult& hit : penetrations)
        {
            const FVector normal = hit.Normal.GetSafeNormal();
            velocity -= normal * FMath::Min(0.0, FVector::DotProduct(velocity, normal));
        }
        sync.SetTransforms_WorldSpace(finalPosition, primitive->GetComponentRotation(), velocity,
            sync.GetAngularVelocityDegrees_WorldSpace(), nullptr, NAME_None);
        Log(query.IsOverlapping(finalPosition) == true ? TEXT("PenetrationPartial") : TEXT("PenetrationResolved"),
            position + adjustment);
        return;
    }

    if (gravity.IsNearlyZero() == true)
    {
        bIsRecovering = false;
        Log(TEXT("NoGravity"), position);
        return;
    }

    if (requestedDrop < -UE_KINDA_SMALL_NUMBER
        || (requestedDrop > UE_KINDA_SMALL_NUMBER
            && actualDrop >= FMath::Min(requestedDrop * 0.5, ContactDistance)))
    {
        bIsRecovering = false;
        Log(requestedDrop < -UE_KINDA_SMALL_NUMBER ? TEXT("Ascending") : TEXT("NormalDownwardProgress"), position);
        return;
    }
    if (bIsRecovering == false && displacement.SizeSquared() > FMath::Square(ContactDistance))
    {
        Log(TEXT("NormalMovementProgress"), position);
        return;
    }

    const UCommonLegacyMovementSettings* settings = mover->FindSharedSettings_Mutable<UCommonLegacyMovementSettings>();
    if (settings == nullptr)
    {
        bIsRecovering = false;
        Log(TEXT("NoSharedSettings"), position);
        return;
    }

    const FFloorCheckSettings floorSettings = MakeFloorSettings(*settings);
    const FVector intent = FVector::VectorPlaneProject(requestedMove, gravityDown).GetSafeNormal();
    TArray<FHitResult> contacts;
    if (query.Sweep(position, position + gravityDown * ContactDistance, contact) == true)
    {
        contacts.Add(contact);
        FFloorCheckResult floor;
        const bool bLandingValid = contact.bStartPenetrating == false
            && UAirMovementUtils::IsValidLandingSpot(params.MovingComps, position, contact, floorSettings, floor) == true;
        if (bTrace == true)
        {
            UE_LOG(LogTemp, Warning, TEXT("[EMFallingTrace] V104 Floor Instance=%p Actor=%s Component=%s Dist=%.3f N=%s ImpactN=%s Pen=%d Land=%d SweepDist=%.2f SlopeCos=%.3f Settings=%s"),
                static_cast<const void*>(this), *GetNameSafe(contact.GetActor()), *GetNameSafe(contact.GetComponent()),
                contact.Distance, *contact.Normal.ToCompactString(), *contact.ImpactNormal.ToCompactString(),
                static_cast<int32>(contact.bStartPenetrating), static_cast<int32>(bLandingValid),
                floorSettings.FloorSweepDistance, floorSettings.MaxWalkSlopeCosine, *GetNameSafe(settings->GetClass()));
        }
        if (bLandingValid == true)
        {
            FMoverDefaultSyncState& sync = outputState.SyncState.SyncStateCollection.FindOrAddMutableDataByType<FMoverDefaultSyncState>();
            FVector velocity = sync.GetVelocity_WorldSpace();
            FRelativeBaseInfo baseInfo;
            ProcessLanded(floor, position, velocity, baseInfo, outputState);
            sync.SetTransforms_WorldSpace(position, primitive->GetComponentRotation(), velocity,
                sync.GetAngularVelocityDegrees_WorldSpace(), baseInfo.MovementBase.Get(), baseInfo.BoneName);
            bIsRecovering = false;
            Log(TEXT("LandingRecovered"), position);
            return;
        }
    }

    FVector probeAxis = intent;
    if (probeAxis.IsNearlyZero() == true)
    {
        FVector other;
        gravityDown.FindBestAxisVectors(probeAxis, other);
    }
    for (int32 index = 0; index < DirectionSamples; ++index)
    {
        const FVector direction = FQuat(gravityDown, 2.0 * UE_PI * index / DirectionSamples).RotateVector(probeAxis);
        FHitResult hit;
        if (query.Sweep(position, position + direction * ContactDistance, hit) == true
            && hit.bStartPenetrating == false
            && contacts.ContainsByPredicate([&hit](const FHitResult& previous)
            {
                return previous.GetComponent() == hit.GetComponent() && FVector::DotProduct(previous.Normal, hit.Normal) > 0.99;
            }) == false)
        {
            contacts.Add(hit);
        }
    }

    if (bTrace == true && bIsLoggingRecovery == true)
    {
        for (const FHitResult& hit : contacts)
        {
            UE_LOG(LogTemp, Log, TEXT("[EMFallingTrace] V104 Contact Instance=%p Actor=%s Component=%s Dist=%.3f N=%s ImpactN=%s"),
                static_cast<const void*>(this), *GetNameSafe(hit.GetActor()), *GetNameSafe(hit.GetComponent()),
                hit.Distance, *hit.Normal.ToCompactString(), *hit.ImpactNormal.ToCompactString());
        }
    }
    if (contacts.IsEmpty() == true)
    {
        bIsRecovering = false;
        Log(TEXT("NoBlockingContact"), position);
        return;
    }

    contact = contacts[0];
    if (TryHandleBlockedContact(params, outputState, contact, gravityDown) == true)
    {
        bIsRecovering = false;
        Log(TEXT("CustomContactHandled"), position);
        return;
    }

    const double speed = FMath::Max(0.0, static_cast<double>(settings->MaxSpeed));
    const double maxStep = speed * deltaTime;
    if (maxStep <= UE_KINDA_SMALL_NUMBER)
    {
        bIsRecovering = false;
        Log(TEXT("ZeroRecoverySpeed"), position);
        return;
    }

    bIsRecovering = FindRecoveryGoal(query, params, floorSettings, gravityDown, contact, contacts,
        RecoveryGoal, RecoveryExitGoal);
    if (bIsRecovering == false)
    {
        Log(TEXT("NoEscape"), position);
        return;
    }

    RecoveryLastPosition = position;
    if (bTrace == true)
    {
        UE_LOG(LogTemp, Warning, TEXT("[EMFallingTrace] V104 EscapeSelected Instance=%p Root=%s Goal=%s ExitGoal=%s Lift=%.2f"),
            static_cast<const void*>(this), *position.ToCompactString(), *RecoveryGoal.ToCompactString(),
            *RecoveryExitGoal.ToCompactString(), -FVector::DotProduct(RecoveryGoal - position, gravityDown));
    }
    StepRecovery(params, outputState, gravityDown, maxStep, deltaTime, bTrace);
}

void UEMMoverFallingMode::LogRecovery(bool bTrace, const TCHAR* reason, const FSimulationTickParams& params,
    const FVector& initialPosition, const FHitResult& contact, const FVector& goal, int32 penetrationCount)
{
    if (bTrace == false)
    {
        return;
    }

    const UPrimitiveComponent* primitive = params.MovingComps.UpdatedPrimitive.Get();
    const FVector position = IsValid(primitive) == true ? primitive->GetComponentLocation() : initialPosition;
    UE_LOG(LogTemp, Warning, TEXT("[EMFallingTrace] V104 Result Owner=%s Instance=%p Reason=%s Root=%s Vel=%s Delta=%s Goal=%s Hit=%s Comp=%s Normal=%s Pen=%d Depth=%.2f Count=%d"),
        *GetNameSafe(IsValid(primitive) == true ? primitive->GetOwner() : nullptr), static_cast<const void*>(this),
        reason, *position.ToCompactString(), *params.ProposedMove.LinearVelocity.ToCompactString(),
        *(position - initialPosition).ToCompactString(), *goal.ToCompactString(),
        *GetNameSafe(contact.GetActor()), *GetNameSafe(contact.GetComponent()), *contact.Normal.ToCompactString(),
        static_cast<int32>(contact.bStartPenetrating), contact.PenetrationDepth, penetrationCount);
}
