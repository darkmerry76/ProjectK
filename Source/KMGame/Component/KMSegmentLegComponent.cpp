#include "KMSegmentLegComponent.h"

#include "Components/SkeletalMeshComponent.h"
#include "Engine/SkeletalMesh.h"
#include "GameFramework/Actor.h"
#include "UObject/UObjectGlobals.h"

UKMSegmentLegComponent::UKMSegmentLegComponent()
{
    PrimaryComponentTick.bCanEverTick = false;
}

void UKMSegmentLegComponent::BeginPlay()
{
    Super::BeginPlay();

    if (BuildOnBeginPlay)
    {
        RebuildLegs();
    }
}

void UKMSegmentLegComponent::EndPlay(const EEndPlayReason::Type endPlayReason)
{
    ClearLegs();
    Super::EndPlay(endPlayReason);
}

USkeletalMeshComponent* UKMSegmentLegComponent::ResolveBodyMesh() const
{
    AActor* owner = GetOwner();
    if (!owner)
    {
        return nullptr;
    }

    if (UActorComponent* component = BodyMeshReference.GetComponent(owner))
    {
        if (USkeletalMeshComponent* body = Cast<USkeletalMeshComponent>(component))
        {
            return body->GetOwner() == owner ? body : nullptr;
        }
    }

    TArray<USkeletalMeshComponent*> meshes;
    owner->GetComponents(meshes);
    // Never guess when several skeletal meshes exist.
    return meshes.Num() == 1 ? meshes[0] : nullptr;
}

void UKMSegmentLegComponent::RebuildLegs()
{
    if (!IsInGameThread())
    {
        return;
    }

    ClearLegs();

    AActor* owner = GetOwner();
    USkeletalMeshComponent* body = ResolveBodyMesh();
    if (!owner || !body || !body->IsRegistered() || !body->GetSkeletalMeshAsset())
    {
        UE_LOG(LogTemp, Warning, TEXT("[SegmentLeg] Select a valid body skeletal mesh component."));
        return;
    }

    LegComponents.SetNum(Legs.Num());
    int32 createdCount = 0;

    for (int32 index = 0; index < Legs.Num(); ++index)
    {
        const FKMSegmentLegConfig& config = Legs[index];
        if (!config.Enabled)
        {
            continue;
        }

        USkeletalMesh* mesh = config.LegMesh ? config.LegMesh.Get() : DefaultLegMesh.Get();
        if (!mesh || config.AttachBone.IsNone() || !body->DoesSocketExist(config.AttachBone))
        {
            UE_LOG(LogTemp, Warning, TEXT("[SegmentLeg] Invalid leg %d (%s), attach=%s"),
                index, *config.LegName.ToString(), *config.AttachBone.ToString());
            continue;
        }

        const FName baseName = config.LegName.IsNone()
            ? FName(*FString::Printf(TEXT("SegmentLeg_%d"), index)) : config.LegName;
        const FName uniqueName = MakeUniqueObjectName(owner, USkeletalMeshComponent::StaticClass(), baseName);
        USkeletalMeshComponent* leg = NewObject<USkeletalMeshComponent>(owner, uniqueName, RF_Transient);
        if (!leg)
        {
            continue;
        }

        leg->SetSkeletalMesh(mesh);
        leg->SetCollisionEnabled(ECollisionEnabled::NoCollision);
        leg->SetGenerateOverlapEvents(false);
        leg->SetCanEverAffectNavigation(false);
        // Attachment-only test: no AnimBlueprint evaluation on each leg.
        leg->SetAnimationMode(EAnimationMode::AnimationSingleNode);
        leg->bPauseAnims = true;
        leg->SetupAttachment(body, config.AttachBone);
        leg->SetRelativeTransform(config.RelativeTransform);

        owner->AddInstanceComponent(leg);
        leg->RegisterComponent();
        leg->AddTickPrerequisiteComponent(body);
        LegComponents[index] = leg;
        ++createdCount;
    }

    UE_LOG(LogTemp, Log, TEXT("[SegmentLeg] Created %d / %d legs on %s"),
        createdCount, Legs.Num(), *body->GetName());
}

void UKMSegmentLegComponent::ClearLegs()
{
    for (USkeletalMeshComponent* leg : LegComponents)
    {
        if (IsValid(leg))
        {
            if (AActor* owner = leg->GetOwner())
            {
                owner->RemoveInstanceComponent(leg);
            }
            leg->DestroyComponent();
        }
    }
    LegComponents.Reset();
}

USkeletalMeshComponent* UKMSegmentLegComponent::GetLegComponent(int32 legIndex) const
{
    return LegComponents.IsValidIndex(legIndex) ? LegComponents[legIndex].Get() : nullptr;
}
