#pragma once

#include "CoreMinimal.h"

class USkeletalMesh;
class USkeleton;
struct FReferenceSkeleton;

class FSkeletalMeshScaler
{
public:

    static bool Scale(
        USkeletalMesh* SkeletalMesh,
        double ScaleFactor
    );

    static void CommandScale(
        const TArray<FString>& Args
    );

private:

    static bool ValidateSkeleton(
        const USkeletalMesh* SkeletalMesh,
        const USkeleton* Skeleton
    );

    static bool ValidateSharedSkeleton(
        const USkeletalMesh* SkeletalMesh
    );

    static bool ScaleMeshDescription(
        FMeshDescription& MeshDescription,
        double ScaleFactor
    );

    static void ScaleReferenceSkeleton(
        FReferenceSkeleton& RefSkeleton,
        USkeleton* Skeleton,
        double ScaleFactor
    );

    static bool SaveAsset(
        UObject* Asset
    );
};