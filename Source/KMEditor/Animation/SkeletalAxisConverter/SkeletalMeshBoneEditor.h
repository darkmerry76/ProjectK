#pragma once

#include "CoreMinimal.h"

class USkeletalMesh;

class FSkeletalMeshBoneEditor
{
public:

    static bool AddBone(
        USkeletalMesh* skeletalMesh,
        const FString& bonePath);

    static bool AddBones(
        USkeletalMesh* skeletalMesh,
        const TArray<FString>& bonePaths);

    static void CommandAddBone(
        const TArray<FString>& args);

private:

    static bool SaveAsset(UObject* asset);
};