#pragma once

#include "CoreMinimal.h"
#include "Components/ActorComponent.h"
#include "Engine/EngineTypes.h"
#include "KMSegmentLegComponent.generated.h"

class USkeletalMesh;
class USkeletalMeshComponent;

USTRUCT(BlueprintType)
struct FKMSegmentLegConfig
{
    GENERATED_BODY()

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Leg")
    FName LegName = NAME_None;

    // Body bone or socket, not a bone in the leg mesh.
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Leg")
    FName AttachBone = NAME_None;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Leg")
    TObjectPtr<USkeletalMesh> LegMesh = nullptr;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Leg")
    FTransform RelativeTransform = FTransform::Identity;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Leg")
    bool Enabled = true;
};

UCLASS(ClassGroup = (Segment), meta = (BlueprintSpawnableComponent))
class KMGAME_API UKMSegmentLegComponent : public UActorComponent
{
    GENERATED_BODY()

public:
    UKMSegmentLegComponent();

    // Select the body mesh explicitly when the owner has multiple meshes.
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Segment|Legs")
    FComponentReference BodyMeshReference;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Segment|Legs")
    TObjectPtr<USkeletalMesh> DefaultLegMesh = nullptr;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Segment|Legs", meta = (TitleProperty = "LegName"))
    TArray<FKMSegmentLegConfig> Legs;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Segment|Legs")
    bool BuildOnBeginPlay = true;

    UFUNCTION(BlueprintCallable, Category = "Segment|Legs")
    void RebuildLegs();

    UFUNCTION(BlueprintCallable, Category = "Segment|Legs")
    void ClearLegs();

    UFUNCTION(BlueprintPure, Category = "Segment|Legs")
    USkeletalMeshComponent* GetLegComponent(int32 legIndex) const;

protected:
    virtual void BeginPlay() override;
    virtual void EndPlay(const EEndPlayReason::Type endPlayReason) override;

private:
    USkeletalMeshComponent* ResolveBodyMesh() const;

    // Entries retain the same indices as Legs, including disabled/invalid entries.
    UPROPERTY(Transient)
    TArray<TObjectPtr<USkeletalMeshComponent>> LegComponents;
};
