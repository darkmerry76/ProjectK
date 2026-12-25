#include "EMPawnMoverComponent.h"
#include "Components/BoxComponent.h"
#include "Components/CapsuleComponent.h"
#include "Components/SphereComponent.h"
#include "CollisionQueryParams.h"
#include "CollisionShape.h"
#include "Engine/World.h"
#include "GameFramework/Pawn.h"
#include "DefaultMovementSet/InstantMovementEffects/BasicInstantMovementEffects.h"

DEFINE_LOG_CATEGORY_STATIC(LogEMPawnMoverRecovery, Log, All);

UEMPawnMoverComponent::UEMPawnMoverComponent() : Super()
{
}

void UEMPawnMoverComponent::InitializeComponent()
{
    bool bInitialized = HasBeenInitialized();
    TGuardValue<bool> initializeComponentGuard(bInitialized, true);

    UActorComponent::InitializeComponent();

    const UWorld* myWorld = GetWorld();
    if (IsValid(myWorld))
    {
        FindDefaultUpdatedComponent();

        if (myWorld->IsGameWorld() == true)
        {
            if (UPrimitiveComponent* primitive = Cast<UPrimitiveComponent>(GetUpdatedComponent()))
            {
                if (primitive->IsQueryCollisionEnabled() == true)
                {
                    const FVector start = primitive->GetComponentLocation();
                    FVector location;
                    if (FindNonOverlappingLocation(start, FVector::ZeroVector, 0.0, location) == true)
                    {
                        if (location.Equals(start) == false)
                        {
                            primitive->SetWorldLocation(location, false, nullptr, ETeleportType::TeleportPhysics);
                            // UE_LOG(LogEMPawnMoverRecovery, Log, TEXT("%s: Initial penetration resolved. %s -> %s"),
                                // *GetNameSafe(GetOwner()), *start.ToString(), *location.ToString());
                        }
                    }
                    else
                    {
                        UE_LOG(LogEMPawnMoverRecovery, Warning, TEXT("%s: No safe initial location found at %s"),
                            *GetNameSafe(GetOwner()), *start.ToString());
                    }
                }
            }
        }

        if (IsValid(BackendClass))
        {
            UActorComponent* newLiaisonComp = Cast<UActorComponent>(GetOwner()->FindComponentByInterface<IMoverBackendLiaisonInterface>());
            if (!IsValid(newLiaisonComp))
            {
                newLiaisonComp = NewObject<UActorComponent>(this, BackendClass, TEXT("BackendLiaisonComponent"));
            }

            BackendLiaisonComp.SetObject(newLiaisonComp);
            BackendLiaisonComp.SetInterface(CastChecked<IMoverBackendLiaisonInterface>(newLiaisonComp));
            if (BackendLiaisonComp)
            {
                newLiaisonComp->RegisterComponent();
                if (!newLiaisonComp->HasBeenInitialized())
                {
                    newLiaisonComp->InitializeComponent();
                }
                newLiaisonComp->SetNetAddressable();
            }
        }
        else
        {
            UE_LOGF(LogMover, Error, "No backend class set on %ls. Mover actor will not function.", *GetNameSafe(GetOwner()));
        }
    }

    FMoverSyncState defaultMoverSyncState;
    GetDefaultInputAndState(OUT CachedLastProducedInputCmd, OUT defaultMoverSyncState, OUT CachedLastAuxState);
    MoverSyncStateDoubleBuffer.SetBufferedData(defaultMoverSyncState);
    CachedLastUsedInputCmd = CachedLastProducedInputCmd;
    LastMoverDefaultSyncState = MoverSyncStateDoubleBuffer.GetReadable().SyncStateCollection.FindDataByType<FMoverDefaultSyncState>();
}

FVector UEMPawnMoverComponent::ConsumeInputVector() const
{
    APawn* ownerPawn = Cast<APawn>(GetOwner());
    if (!IsValid(ownerPawn))
    {
        return FVector::ZeroVector;
    }
    return ownerPawn->Internal_ConsumeMovementInputVector();
}

void UEMPawnMoverComponent::SetAnimRootMotionTranslationScale(const FVector& newScale)
{
    RootMotionTranslationScale = newScale;
}

const FVector& UEMPawnMoverComponent::GetAnimRootMotionTranslationScale() const
{
    return RootMotionTranslationScale;
}

void UEMPawnMoverComponent::TickComponent(float deltaTime, enum ELevelTick tickType, FActorComponentTickFunction* thisTickFunction)
{
    Super::TickComponent(deltaTime, tickType, thisTickFunction);
}

void UEMPawnMoverComponent::EndPlay(const EEndPlayReason::Type endPlayReason)
{
    Super::EndPlay(endPlayReason);
}

bool UEMPawnMoverComponent::FindNonOverlappingLocation(const FVector& requestedLocation,
    const FVector& preferredDirection, double maxSearchDistance, FVector& outLocation) const
{
    const FVector start = requestedLocation;
    const FVector preference = preferredDirection;
    outLocation = start;

    const UPrimitiveComponent* primitive = Cast<UPrimitiveComponent>(GetUpdatedComponent());
    const UWorld* world = GetWorld();
    if (IsValid(primitive) == false || IsValid(world) == false ||
        start.ContainsNaN() == true || preference.ContainsNaN() == true ||
        FMath::IsFinite(maxSearchDistance) == false || maxSearchDistance < 0.0)
    {
        return false;
    }

    FCollisionShape shape;
    FVector extent;
    if (const UCapsuleComponent* capsule = Cast<UCapsuleComponent>(primitive))
    {
        const double radius = capsule->GetScaledCapsuleRadius();
        const double halfHeight = capsule->GetScaledCapsuleHalfHeight();
        shape = FCollisionShape::MakeCapsule(static_cast<float>(radius), static_cast<float>(halfHeight));
        extent = FVector(radius, radius, halfHeight);
    }
    else if (const USphereComponent* sphere = Cast<USphereComponent>(primitive))
    {
        const double radius = sphere->GetScaledSphereRadius();
        shape = FCollisionShape::MakeSphere(static_cast<float>(radius));
        extent = FVector(radius);
    }
    else if (const UBoxComponent* box = Cast<UBoxComponent>(primitive))
    {
        extent = box->GetScaledBoxExtent();
        shape = FCollisionShape::MakeBox(extent);
    }
    else
    {
        return false;
    }

    if (extent.GetMin() <= UE_KINDA_SMALL_NUMBER)
    {
        return false;
    }

    const FCollisionResponseContainer& channels = primitive->GetCollisionResponseToChannels();
    FCollisionQueryParams params(SCENE_QUERY_STAT(EMMoverPenetrationRecovery), false, GetOwner());
    params.bIgnoreTouches = true;
    params.AddIgnoredComponent(primitive);

    for (const AActor* actor : primitive->GetMoveIgnoreActors())
    {
        if (IsValid(actor) == true)
        {
            params.AddIgnoredActor(actor);
        }
    }

    for (const UPrimitiveComponent* component : primitive->GetMoveIgnoreComponents())
    {
        if (IsValid(component) == true)
        {
            params.AddIgnoredComponent(component);
        }
    }

    if (primitive->IsQueryCollisionEnabled() == false)
    {
        bool bHasBlockingResponse = false;
        for (int32 channel = 0; channel < static_cast<int32>(ECC_MAX); ++channel)
        {
            if (channels.GetResponse(static_cast<ECollisionChannel>(channel)) == ECR_Block)
            {
                bHasBlockingResponse = true;
                break;
            }
        }

        if (bHasBlockingResponse == false)
        {
            return false;
        }
    }

    const FCollisionResponseParams responses(channels);
    const FQuat rotation = primitive->GetComponentQuat();
    const ECollisionChannel channel = primitive->GetCollisionObjectType();
    const auto IsClear = [&](const FVector& location)
    {
        return world->OverlapBlockingTestByChannel(location, rotation, channel, shape, params, responses) == false;
    };

    if (IsClear(start) == true)
    {
        return true;
    }

    const FVector preferred = preference.GetSafeNormal();
    const bool bHasPreference = preferred.IsNearlyZero() == false;
    const FVector axis = bHasPreference == true ? preferred : FVector::UpVector;
    FVector side;
    FVector tangent;
    axis.FindBestAxisVectors(side, tangent);

    TArray<FVector, TInlineAllocator<26>> directions;
    directions.Add(axis);

    for (int32 axial = 1; axial >= -1; --axial)
    {
        if (bHasPreference == true && axial < 0)
        {
            continue;
        }

        for (int32 x = -1; x <= 1; ++x)
        {
            for (int32 y = -1; y <= 1; ++y)
            {
                if (x == 0 && y == 0 && axial >= 0)
                {
                    continue;
                }

                directions.Add((axis * axial + side * x + tangent * y).GetSafeNormal());
            }
        }
    }

    const double searchDistance = maxSearchDistance > 0.0 ? maxSearchDistance : extent.GetMax() * 4.0;
    const double step = FMath::Max(extent.GetMin() * 0.5, searchDistance / 32.0);
    const int32 count = FMath::Clamp(FMath::CeilToInt(searchDistance / step), 1, 32);

    for (int32 index = 1; index <= count; ++index)
    {
        const double distance = FMath::Min(step * index, searchDistance);
        double bestDistance = TNumericLimits<double>::Max();

        for (const FVector& direction : directions)
        {
            if (IsClear(start + direction * distance) == false)
            {
                continue;
            }

            double lower = FMath::Max(0.0, step * (index - 1));
            double upper = distance;

            for (int32 refine = 0; refine < 12 && upper - lower > 1.0; ++refine)
            {
                const double middle = (lower + upper) * 0.5;
                if (IsClear(start + direction * middle) == true)
                {
                    upper = middle;
                }
                else
                {
                    lower = middle;
                }
            }

            if (upper < bestDistance)
            {
                bestDistance = upper;
                outLocation = start + direction * upper;
            }
        }

        if (bestDistance < TNumericLimits<double>::Max())
        {
            return true;
        }
    }

    return false;
}

bool UEMPawnMoverComponent::ResolvePenetration(const FVector& requestedLocation,
    const FVector& preferredDirection, double maxSearchDistance, FVector& outLocation)
{
    if (FindNonOverlappingLocation(requestedLocation, preferredDirection, maxSearchDistance, outLocation) == false)
    {
        return false;
    }

    const AActor* owner = GetOwner();
    const USceneComponent* updated = GetUpdatedComponent();
    if (IsValid(owner) == false || IsValid(updated) == false || updated != owner->GetRootComponent() ||
        HasBeenInitialized() == false || BackendLiaisonComp.GetObject() == nullptr)
    {
        return false;
    }

    if (updated->GetComponentLocation().Equals(outLocation) == true)
    {
        return true;
    }

    TSharedPtr<FTeleportEffect> effect = MakeShared<FTeleportEffect>();
    effect->TargetLocation = outLocation;
    effect->bUseActorRotation = true;
    QueueInstantMovementEffect(effect);
    return true;
}
