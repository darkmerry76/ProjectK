#pragma once

#include "CoreMinimal.h"
#include "KMSkeletalMeshComponent.generated.h"

UCLASS(Blueprintable, BlueprintType, meta=(BlueprintSpawnableComponent))
class KMGAME_API UKMSkeletalMeshComponent : public USkeletalMeshComponent
{
	GENERATED_UCLASS_BODY()
	
protected:
	UPROPERTY(EditAnywhere, Category = "Segment|Bounds", meta = (ClampMin = "0.0"))
	float DynamicBoundsPadding = 100.0f;
	
	UPROPERTY(Transient)
	TArray<TWeakObjectPtr<class UActorComponent>> TransformUpdateComponentChilds;

	FTransform OriginRelativeTransform;
	
public:
	void AttachTransformUpdateComponent(class UActorComponent* newActorComponent);
	void DetachTransformUpdateComponent(class UActorComponent* actorComponent);

	void RestoreDefaultRelativeTransform();
	
	virtual FBoxSphereBounds CalcBounds(const FTransform& localToWorld) const override;
	
protected:
	virtual void BeginPlay() override;
	virtual void OnRegister() override;
	virtual void EndPlay(const EEndPlayReason::Type endPlayReason) override;
	virtual void OnUnregister() override;
	
	virtual void FinalizeBoneTransform() override;
	virtual void SetMaterial(int32 elementIndex, UMaterialInterface* material) override;

	virtual void TickComponent(float deltaTime, enum ELevelTick tickType, FActorComponentTickFunction* thisTickFunction) override;
};