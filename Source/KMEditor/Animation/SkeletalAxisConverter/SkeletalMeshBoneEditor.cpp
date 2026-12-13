#include "SkeletalMeshBoneEditor.h"

#include "Engine/SkeletalMesh.h"
#include "Animation/Skeleton.h"
#include "ReferenceSkeleton.h"
#include "SkeletonModifier.h"

#include "HAL/IConsoleManager.h"
#include "Misc/PackageName.h"

#include "UObject/Package.h"
#include "UObject/SavePackage.h"
#include "UObject/StrongObjectPtr.h"

#include "SkinnedAssetCompiler.h"

DEFINE_LOG_CATEGORY_STATIC(
    LogSkeletalMeshBoneEditor,
    Log,
    All);

static FAutoConsoleCommand GSkeletalMeshAddBoneCommand(
    TEXT("SkeletalMeshConverter.AddBone"),

    TEXT("Add bones to a skeletal mesh. ")
    TEXT("Usage: SkeletalMeshPath root/pelvis/new_bone"),

    FConsoleCommandWithArgsDelegate::CreateStatic(
        &FSkeletalMeshBoneEditor::CommandAddBone)
);

bool FSkeletalMeshBoneEditor::AddBone(
	USkeletalMesh* skeletalMesh,
	const FString& bonePath)
{
	TArray<FString> bonePaths;
	bonePaths.Add(bonePath);

	return AddBones(
		skeletalMesh,
		bonePaths);
}

bool FSkeletalMeshBoneEditor::AddBones(
    USkeletalMesh* skeletalMesh,
    const TArray<FString>& bonePaths)
{
    if (!IsInGameThread() ||
        !IsValid(skeletalMesh) ||
        bonePaths.IsEmpty())
    {
        return false;
    }

    USkeleton* skeleton =
        skeletalMesh->GetSkeleton();

    if (!IsValid(skeleton))
    {
        UE_LOG(LogSkeletalMeshBoneEditor, Error,
            TEXT("Invalid Skeleton"));

        return false;
    }

    FSkinnedAssetCompilingManager::Get()
        .FinishAllCompilation();

    const int32 originalBoneCount =
        skeletalMesh->GetRefSkeleton().GetRawBoneNum();

    // =====================================
    // 1. Skeleton Modifier 생성
    // =====================================

    TStrongObjectPtr<USkeletonModifier> modifier(
        NewObject<USkeletonModifier>(
            GetTransientPackage()));

    if (!modifier->SetSkeletalMesh(skeletalMesh))
    {
        UE_LOG(LogSkeletalMeshBoneEditor, Error,
            TEXT("SetSkeletalMesh Failed"));

        return false;
    }

    TArray<FName> addedBones;

    // =====================================
    // 2. Bone Path 순회
    // =====================================

    for (const FString& bonePath : bonePaths)
    {
        TArray<FString> boneNames;

        bonePath.ParseIntoArray(
            boneNames,
            TEXT("/"),
            false);

        if (boneNames.Num() < 2)
        {
            UE_LOG(LogSkeletalMeshBoneEditor, Error,
                TEXT("Invalid Bone Path : %s"),
                *bonePath);

            return false;
        }

        for (FString& boneName : boneNames)
        {
            boneName.TrimStartAndEndInline();

            if (boneName.IsEmpty() ||
                FName(*boneName).IsNone())
            {
                UE_LOG(LogSkeletalMeshBoneEditor, Error,
                    TEXT("Invalid Bone Name : %s"),
                    *bonePath);

                return false;
            }
        }

        FName parentName = NAME_None;

        // =================================
        // 3. 계층 순서대로 Bone 처리
        // =================================

        for (int32 i = 0; i < boneNames.Num(); ++i)
        {
            const FName boneName(*boneNames[i]);

            const FReferenceSkeleton& refSkeleton =
                modifier->GetReferenceSkeleton();

            const int32 boneIndex =
                refSkeleton.FindRawBoneIndex(boneName);

            // =============================
            // 4. 기존 Bone 확인
            // =============================

            if (boneIndex != INDEX_NONE)
            {
                const int32 parentIndex =
                    refSkeleton.GetRawParentIndex(
                        boneIndex);

                const FName existingParentName =
                    parentIndex == INDEX_NONE
                    ? NAME_None
                    : refSkeleton.GetBoneName(
                        parentIndex);

                if (existingParentName != parentName)
                {
                    UE_LOG(LogSkeletalMeshBoneEditor, Error,
                        TEXT("Bone Parent Mismatch")
                        TEXT(" / Bone : %s")
                        TEXT(" / Existing : %s")
                        TEXT(" / Requested : %s"),
                        *boneName.ToString(),
                        *existingParentName.ToString(),
                        *parentName.ToString());

                    return false;
                }

                UE_LOG(LogSkeletalMeshBoneEditor, Log,
                    TEXT("[Existing] %s"),
                    *boneName.ToString());

                parentName = boneName;

                continue;
            }

            // 기존 Root가 없는 경로는 허용하지 않음

            if (i == 0 || parentName.IsNone())
            {
                UE_LOG(LogSkeletalMeshBoneEditor, Error,
                    TEXT("Root Bone Not Found : %s"),
                    *boneName.ToString());

                return false;
            }

            // =============================
            // 5. 공유 Skeleton 계층 확인
            // =============================

            const FReferenceSkeleton& skeletonRef =
                skeleton->GetReferenceSkeleton();

            const int32 skeletonBoneIndex =
                skeletonRef.FindRawBoneIndex(boneName);

            FTransform localTransform =
                FTransform::Identity;

            if (skeletonBoneIndex != INDEX_NONE)
            {
                const int32 skeletonParentIndex =
                    skeletonRef.GetRawParentIndex(
                        skeletonBoneIndex);

                const FName skeletonParentName =
                    skeletonParentIndex == INDEX_NONE
                    ? NAME_None
                    : skeletonRef.GetBoneName(
                        skeletonParentIndex);

                if (skeletonParentName != parentName)
                {
                    UE_LOG(LogSkeletalMeshBoneEditor, Error,
                        TEXT("Skeleton Bone Parent Mismatch")
                        TEXT(" / Bone : %s"),
                        *boneName.ToString());

                    return false;
                }

                // Skeleton에 이미 존재하는 Bone이면
                // 기존 Reference Transform 사용

                localTransform =
                    skeletonRef.GetRawRefBonePose()[
                        skeletonBoneIndex];
            }

            // =============================
            // 6. 신규 Bone 생성
            // =============================

            if (!modifier->AddBone(
                boneName,
                parentName,
                localTransform))
            {
                UE_LOG(LogSkeletalMeshBoneEditor, Error,
                    TEXT("AddBone Failed : %s"),
                    *boneName.ToString());

                return false;
            }

            addedBones.Add(boneName);

            UE_LOG(LogSkeletalMeshBoneEditor, Log,
                TEXT("[Added] %s / Parent : %s"),
                *boneName.ToString(),
                *parentName.ToString());

            parentName = boneName;
        }
    }

    // =====================================
    // 7. 변경 사항이 없으면 종료
    // =====================================

    if (addedBones.IsEmpty())
    {
        UE_LOG(LogSkeletalMeshBoneEditor, Log,
            TEXT("All Bones Already Exist"));

        return true;
    }

    // =====================================
    // 8. SkeletalMesh에 반영
    // =====================================

    skeletalMesh->Modify();
    skeleton->Modify();

    if (!modifier->CommitSkeletonToSkeletalMesh())
    {
        UE_LOG(LogSkeletalMeshBoneEditor, Error,
            TEXT("CommitSkeletonToSkeletalMesh Failed"));

        return false;
    }

    FSkinnedAssetCompilingManager::Get()
        .FinishAllCompilation();

    skeleton = skeletalMesh->GetSkeleton();

    if (!IsValid(skeleton))
    {
        return false;
    }

    // =====================================
    // 9. Skeleton 병합 확인
    // =====================================

    bool bNeedMerge = false;

    for (const FName& boneName : addedBones)
    {
        if (skeleton->GetReferenceSkeleton()
            .FindRawBoneIndex(boneName) == INDEX_NONE)
        {
            bNeedMerge = true;
            break;
        }
    }

    if (bNeedMerge)
    {
        if (!skeleton->MergeAllBonesToBoneTree(
            skeletalMesh))
        {
            UE_LOG(LogSkeletalMeshBoneEditor, Error,
                TEXT("MergeAllBonesToBoneTree Failed"));

            return false;
        }

        skeleton->PostEditChange();
    }

    // =====================================
    // 10. 생성된 Bone 검증
    // =====================================

    for (const FName& boneName : addedBones)
    {
        const int32 meshBoneIndex =
            skeletalMesh->GetRefSkeleton()
                .FindRawBoneIndex(boneName);

        const int32 skeletonBoneIndex =
            skeleton->GetReferenceSkeleton()
                .FindRawBoneIndex(boneName);

        if (meshBoneIndex == INDEX_NONE ||
            skeletonBoneIndex == INDEX_NONE)
        {
            UE_LOG(LogSkeletalMeshBoneEditor, Error,
                TEXT("Bone Validation Failed : %s"),
                *boneName.ToString());

            return false;
        }

        UE_LOG(LogSkeletalMeshBoneEditor, Log,
            TEXT("[Verified] %s")
            TEXT(" / MeshIndex : %d")
            TEXT(" / SkeletonIndex : %d"),
            *boneName.ToString(),
            meshBoneIndex,
            skeletonBoneIndex);
    }

    // =====================================
    // 11. Asset 저장
    // =====================================

    skeletalMesh->MarkPackageDirty();
    skeleton->MarkPackageDirty();

    const bool bSkeletonSaved =
        SaveAsset(skeleton);

    const bool bMeshSaved =
        SaveAsset(skeletalMesh);

    if (!bSkeletonSaved || !bMeshSaved)
    {
        UE_LOG(LogSkeletalMeshBoneEditor, Error,
            TEXT("Asset Save Failed"));

        return false;
    }

    // =====================================
    // 12. 결과 출력
    // =====================================

    UE_LOG(LogSkeletalMeshBoneEditor, Log,
        TEXT("===================================="));

    UE_LOG(LogSkeletalMeshBoneEditor, Log,
        TEXT("Add Bones Success"));

    UE_LOG(LogSkeletalMeshBoneEditor, Log,
        TEXT("SkeletalMesh : %s"),
        *skeletalMesh->GetName());

    UE_LOG(LogSkeletalMeshBoneEditor, Log,
        TEXT("Skeleton : %s"),
        *skeleton->GetName());

    UE_LOG(LogSkeletalMeshBoneEditor, Log,
        TEXT("Original Bones : %d"),
        originalBoneCount);

    UE_LOG(LogSkeletalMeshBoneEditor, Log,
        TEXT("Added Bones : %d"),
        addedBones.Num());

    UE_LOG(LogSkeletalMeshBoneEditor, Log,
        TEXT("Total Bones : %d"),
        skeletalMesh->GetRefSkeleton()
            .GetRawBoneNum());

    UE_LOG(LogSkeletalMeshBoneEditor, Log,
        TEXT("===================================="));

    return true;
}

bool FSkeletalMeshBoneEditor::SaveAsset(
    UObject* asset)
{
    if (!IsValid(asset))
    {
        return false;
    }

    UPackage* package =
        asset->GetOutermost();

    if (!IsValid(package))
    {
        return false;
    }

    FString filename;

    if (!FPackageName::TryConvertLongPackageNameToFilename(
        package->GetName(),
        filename,
        FPackageName::GetAssetPackageExtension()))
    {
        return false;
    }

    FSavePackageArgs saveArgs;

    saveArgs.TopLevelFlags =
        RF_Public | RF_Standalone;

    saveArgs.SaveFlags = SAVE_None;

    return UPackage::SavePackage(
        package,
        asset,
        *filename,
        saveArgs);
}

void FSkeletalMeshBoneEditor::CommandAddBone(
    const TArray<FString>& args)
{
    if (args.Num() < 2)
    {
        UE_LOG(LogSkeletalMeshBoneEditor, Warning,
            TEXT("Usage: SkeletalMeshConverter.AddBone ")
            TEXT("SkeletalMeshPath BonePath [BonePath...]"));

        return;
    }

    USkeletalMesh* skeletalMesh =
        LoadObject<USkeletalMesh>(
            nullptr,
            *args[0]);

    if (!IsValid(skeletalMesh))
    {
        UE_LOG(LogSkeletalMeshBoneEditor, Error,
            TEXT("SkeletalMesh Load Failed : %s"),
            *args[0]);

        return;
    }

    TArray<FString> bonePaths;

    for (int32 i = 1; i < args.Num(); ++i)
    {
        bonePaths.Add(args[i]);
    }

    if (!AddBones(
        skeletalMesh,
        bonePaths))
    {
        UE_LOG(LogSkeletalMeshBoneEditor, Error,
            TEXT("Add Bones Failed"));
    }
}