#include "SkeletalMeshScaler.h"
#include "Engine/SkeletalMesh.h"
#include "Animation/Skeleton.h"
#include "ReferenceSkeleton.h"
#include "MeshDescription.h"
#include "SkeletalMeshAttributes.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "AssetRegistry/IAssetRegistry.h"
#include "AssetRegistry/ARFilter.h"
#include "Modules/ModuleManager.h"
#include "SkinnedAssetCompiler.h"
#include "UObject/Package.h"
#include "UObject/SavePackage.h"
#include "Misc/PackageName.h"
#include "HAL/IConsoleManager.h"
#include "ScopedTransaction.h"
#include "Editor.h"
#include "Engine/SkeletalMeshSocket.h"

DEFINE_LOG_CATEGORY_STATIC(
    LogSkeletalMeshScaler,
    Log,
    All
);

static FAutoConsoleCommand
    GSkeletalMeshScaleCommand(
        TEXT("SkeletalMeshScaler.Scale"),
        TEXT("Scale SkeletalMesh and Skeleton Assets"),
        FConsoleCommandWithArgsDelegate::CreateStatic(
            &FSkeletalMeshScaler::CommandScale
        )
    );

bool FSkeletalMeshScaler::ValidateSkeleton(
    const USkeletalMesh* SkeletalMesh,
    const USkeleton* Skeleton)
{
    if (!IsValid(SkeletalMesh) ||
        !IsValid(Skeleton))
    {
        return false;
    }

    const FReferenceSkeleton& MeshRef =
        SkeletalMesh->GetRefSkeleton();

    const FReferenceSkeleton& SkeletonRef =
        Skeleton->GetReferenceSkeleton();

    const int32 NumBones =
        MeshRef.GetRawBoneNum();

    if (NumBones == 0 ||
        NumBones != SkeletonRef.GetRawBoneNum())
    {
        UE_LOG(LogSkeletalMeshScaler, Error,
            TEXT("Bone Count Mismatch"));

        return false;
    }

    for (int32 Index = 0;
         Index < NumBones;
         ++Index)
    {
        if (MeshRef.GetBoneName(Index) !=
            SkeletonRef.GetBoneName(Index))
        {
            UE_LOG(LogSkeletalMeshScaler, Error,
                TEXT("Bone Name Mismatch : %d"),
                Index);

            return false;
        }

        if (MeshRef.GetParentIndex(Index) !=
            SkeletonRef.GetParentIndex(Index))
        {
            UE_LOG(LogSkeletalMeshScaler, Error,
                TEXT("Bone Hierarchy Mismatch : %d"),
                Index);

            return false;
        }
    }

    return true;
}

bool FSkeletalMeshScaler::ValidateSharedSkeleton(
    const USkeletalMesh* SkeletalMesh)
{
    const USkeleton* Skeleton = SkeletalMesh->GetSkeleton();

    if (!IsValid(Skeleton))
        return false;

    FAssetRegistryModule& RegistryModule =
        FModuleManager::LoadModuleChecked<
            FAssetRegistryModule>(
                TEXT("AssetRegistry")
            );

    IAssetRegistry& Registry =
        RegistryModule.Get();

    Registry.SearchAllAssets(true);
    Registry.WaitForCompletion();

    FARFilter Filter;

    Filter.ClassPaths.Add(
        USkeletalMesh::StaticClass()
            ->GetClassPathName()
    );

    Filter.bRecursiveClasses = true;

    TArray<FAssetData> Assets;

    if (!Registry.GetAssets(Filter, Assets))
        return false;

    const FString SkeletonPath =
        Skeleton->GetPathName();

    for (const FAssetData& Asset : Assets)
    {
        if (Asset.GetSoftObjectPath().ToString() ==
            SkeletalMesh->GetPathName())
        {
            continue;
        }

        FString TagValue;

        if (Asset.GetTagValue(
            FName(TEXT("Skeleton")),
            TagValue))
        {
            const FString ObjectPath =
                FPackageName::ExportTextPathToObjectPath(
                    TagValue
                );

            if (ObjectPath != SkeletonPath)
            {
                // 로딩된 에셋의 실제 참조도 확인
                if (!Asset.IsAssetLoaded())
                    continue;
            }
        }

        USkeletalMesh* OtherMesh =
            Cast<USkeletalMesh>(
                Asset.GetAsset()
            );

        if (IsValid(OtherMesh) &&
            OtherMesh != SkeletalMesh &&
            OtherMesh->GetSkeleton() == Skeleton)
        {
            UE_LOG(LogSkeletalMeshScaler, Error,
                TEXT("Shared Skeleton Detected : %s"),
                *OtherMesh->GetPathName());

            return false;
        }
    }

    return true;
}

bool FSkeletalMeshScaler::ScaleMeshDescription(
    FMeshDescription& MeshDescription,
    double ScaleFactor)
{
    const float FloatScale =
        static_cast<float>(ScaleFactor);

    FSkeletalMeshAttributes Attributes(
        MeshDescription
    );

    // ---------------------------------------
    // 1. Vertex Position
    // ---------------------------------------

    TVertexAttributesRef<FVector3f> Positions =
        Attributes.GetVertexPositions();

    if (!Positions.IsValid())
        return false;

    int32 VertexCount = 0;

    for (const FVertexID VertexID :
         MeshDescription.Vertices().GetElementIDs())
    {
        const FVector3f NewPosition =
            Positions[VertexID] * FloatScale;

        if (NewPosition.ContainsNaN())
            return false;

        Positions[VertexID] = NewPosition;

        ++VertexCount;
    }

    // ---------------------------------------
    // 2. MeshDescription Bone Pose
    // ---------------------------------------

    int32 BoneCount = 0;

    if (Attributes.HasBones())
    {
        if (!Attributes.HasBonePoseAttribute())
            return false;

        auto BonePoses =
            Attributes.GetBonePoses();

        for (const FBoneID BoneID :
             Attributes.Bones().GetElementIDs())
        {
            FTransform BoneTransform =
                BonePoses[BoneID];

            BoneTransform.ScaleTranslation(
                ScaleFactor
            );

            if (BoneTransform.ContainsNaN())
                return false;

            BonePoses[BoneID] =
                BoneTransform;

            ++BoneCount;
        }
    }

    // ---------------------------------------
    // 3. Morph Target Position Delta
    // ---------------------------------------

    const TArray<FName> MorphTargetNames =
        Attributes.GetMorphTargetNames();

    for (const FName MorphName :
         MorphTargetNames)
    {
        if (!Attributes.HasMorphTargetPositionsAttribute(
            MorphName))
        {
            continue;
        }

        auto MorphPositions =
            Attributes.GetVertexMorphPositionDelta(
                MorphName
            );

        if (!MorphPositions.IsValid())
            return false;

        for (const FVertexID VertexID :
             MeshDescription.Vertices().GetElementIDs())
        {
            const FVector3f NewDelta =
                MorphPositions[VertexID] * FloatScale;

            if (NewDelta.ContainsNaN())
                return false;

            MorphPositions[VertexID] =
                NewDelta;
        }
    }

    UE_LOG(LogSkeletalMeshScaler, Log,
        TEXT("Scale MeshDescription Success"));

    UE_LOG(LogSkeletalMeshScaler, Log,
        TEXT("Vertices : %d"),
        VertexCount);

    UE_LOG(LogSkeletalMeshScaler, Log,
        TEXT("Bones : %d"),
        BoneCount);

    UE_LOG(LogSkeletalMeshScaler, Log,
        TEXT("Morph Targets : %d"),
        MorphTargetNames.Num());

    return true;
}

void FSkeletalMeshScaler::ScaleReferenceSkeleton(
    FReferenceSkeleton& RefSkeleton,
    USkeleton* Skeleton,
    double ScaleFactor)
{
    const TArray<FTransform> OriginalPose =
        RefSkeleton.GetRawRefBonePose();

    FReferenceSkeletonModifier Modifier(
        RefSkeleton,
        Skeleton
    );

    for (int32 BoneIndex = 0;
         BoneIndex < OriginalPose.Num();
         ++BoneIndex)
    {
        FTransform NewTransform =
            OriginalPose[BoneIndex];

        NewTransform.ScaleTranslation(
            ScaleFactor
        );

        Modifier.UpdateRefPoseTransform(
            BoneIndex,
            NewTransform
        );
    }
}

bool FSkeletalMeshScaler::SaveAsset(
    UObject* Asset)
{
    if (!IsValid(Asset))
        return false;

    UPackage* Package =
        Asset->GetOutermost();

    if (!Package)
        return false;

    const FString FileName =
        FPackageName::LongPackageNameToFilename(
            Package->GetName(),
            FPackageName::GetAssetPackageExtension()
        );

    Asset->MarkPackageDirty();

    FSavePackageArgs SaveArgs;

    SaveArgs.TopLevelFlags =
        RF_Public | RF_Standalone;

    SaveArgs.SaveFlags = SAVE_None;

    if (!UPackage::SavePackage(
        Package,
        Asset,
        *FileName,
        SaveArgs))
    {
        UE_LOG(LogSkeletalMeshScaler, Error,
            TEXT("Save Failed : %s"),
            *FileName);

        return false;
    }

    UE_LOG(LogSkeletalMeshScaler, Log,
        TEXT("Saved : %s"),
        *FileName);

    return true;
}

bool FSkeletalMeshScaler::Scale(
    USkeletalMesh* SkeletalMesh,
    double ScaleFactor)
{
    // ---------------------------------------
    // 1. Parameter Validation
    // ---------------------------------------

    if (!IsInGameThread() ||
        !IsValid(SkeletalMesh) ||
        !FMath::IsFinite(ScaleFactor) ||
        ScaleFactor <= 0.0)
    {
        UE_LOG(LogSkeletalMeshScaler, Error,
            TEXT("Invalid Scale Parameters"));

        return false;
    }

    if (GEditor && GEditor->PlayWorld)
    {
        UE_LOG(LogSkeletalMeshScaler, Error,
            TEXT("Cannot Scale During PIE"));

        return false;
    }

    if (ScaleFactor == 1.0)
        return true;

    USkeleton* Skeleton =
        SkeletalMesh->GetSkeleton();

    if (!IsValid(Skeleton))
    {
        UE_LOG(LogSkeletalMeshScaler, Error,
            TEXT("Skeleton Not Found"));

        return false;
    }

    // 기존 비동기 Mesh 빌드 완료 대기

    FSkinnedAssetCompilingManager::Get()
        .FinishAllCompilation();

    if (!ValidateSkeleton(
        SkeletalMesh,
        Skeleton))
    {
        return false;
    }

    if (!ValidateSharedSkeleton(SkeletalMesh))
    {
        return false;
    }

    // Clothing 데이터는 이번 버전에서 제외

    if (SkeletalMesh->GetMeshClothingAssets().Num() > 0)
    {
        UE_LOG(LogSkeletalMeshScaler, Error,
            TEXT("Clothing Assets Are Not Supported"));

        return false;
    }

    UE_LOG(LogSkeletalMeshScaler, Log,
        TEXT("================================"));

    UE_LOG(LogSkeletalMeshScaler, Log,
        TEXT("SkeletalMesh Scale Start"));

    UE_LOG(LogSkeletalMeshScaler, Log,
        TEXT("Mesh : %s"),
        *SkeletalMesh->GetPathName());

    UE_LOG(LogSkeletalMeshScaler, Log,
        TEXT("Skeleton : %s"),
        *Skeleton->GetPathName());

    UE_LOG(LogSkeletalMeshScaler, Log,
        TEXT("Scale Factor : %.6f"),
        ScaleFactor);

    // ---------------------------------------
    // 2. Original Bounds
    // ---------------------------------------

    const FBoxSphereBounds OriginalBounds =
        SkeletalMesh->GetImportedBounds();

    const FVector OriginalSize =
        OriginalBounds.BoxExtent * 2.0;

    // ---------------------------------------
    // 3. Prepare LOD MeshDescriptions
    // ---------------------------------------

    const int32 NumLODs =
        SkeletalMesh->GetLODNum();

    TMap<int32, FMeshDescription> ScaledDescriptions;

    for (int32 LODIndex = 0;
         LODIndex < NumLODs;
         ++LODIndex)
    {
        if (!SkeletalMesh->HasMeshDescription(
            LODIndex))
        {
            if (LODIndex == 0)
            {
                UE_LOG(LogSkeletalMeshScaler, Error,
                    TEXT("LOD0 MeshDescription Missing"));

                return false;
            }

            UE_LOG(LogSkeletalMeshScaler, Log,
                TEXT("LOD %d : Generated LOD"),
                LODIndex);

            continue;
        }

        FMeshDescription* SourceDescription =
            SkeletalMesh->GetMeshDescription(
                LODIndex
            );

        if (!SourceDescription)
            return false;

        // 원본을 바로 수정하지 않고 복사본 처리

        FMeshDescription& ScaledDescription =
            ScaledDescriptions.Add(
                LODIndex,
                *SourceDescription
            );

        if (!ScaleMeshDescription(
            ScaledDescription,
            ScaleFactor))
        {
            UE_LOG(LogSkeletalMeshScaler, Error,
                TEXT("Scale LOD %d Failed"),
                LODIndex);

            return false;
        }
    }

    if (!ScaledDescriptions.Contains(0))
        return false;

    // ---------------------------------------
    // 4. Undo Transaction
    // ---------------------------------------

    const FScopedTransaction Transaction(
        FText::FromString(
            TEXT("Scale SkeletalMesh Asset")
        )
    );

    SkeletalMesh->Modify();
    Skeleton->Modify();

    SkeletalMesh->PreEditChange(nullptr);
    Skeleton->PreEditChange(nullptr);

    // ---------------------------------------
    // 5. Scale Reference Skeleton
    // ---------------------------------------

    ScaleReferenceSkeleton(
        SkeletalMesh->GetRefSkeleton(),
        Skeleton,
        ScaleFactor
    );

    // ---------------------------------------
    // 6. Commit All Source LODs
    // ---------------------------------------

    for (int32 LODIndex = 0;
         LODIndex < NumLODs;
         ++LODIndex)
    {
        FMeshDescription* ScaledDescription =
            ScaledDescriptions.Find(LODIndex);

        if (!ScaledDescription)
            continue;

        FMeshDescription* MeshDescription =
            SkeletalMesh->GetMeshDescription(
                LODIndex
            );

        *MeshDescription =
            MoveTemp(*ScaledDescription);

        SkeletalMesh->CommitMeshDescription(
            LODIndex
        );

        UE_LOG(LogSkeletalMeshScaler, Log,
            TEXT("Commit LOD %d Success"),
            LODIndex);
    }

    // ---------------------------------------
    // 7. Update Original Skeleton Asset
    // ---------------------------------------

    Skeleton->UpdateReferencePoseFromMesh(
        SkeletalMesh
    );

    // ---------------------------------------
    // 8. Scale Socket Location
    // ---------------------------------------

    for (USkeletalMeshSocket* Socket :
         SkeletalMesh->GetMeshOnlySocketList())
    {
        if (IsValid(Socket))
        {
            Socket->Modify();

            Socket->RelativeLocation *=
                ScaleFactor;
        }
    }

    for (USkeletalMeshSocket* Socket :
         Skeleton->Sockets)
    {
        if (IsValid(Socket))
        {
            Socket->Modify();

            Socket->RelativeLocation *=
                ScaleFactor;
        }
    }

    // ---------------------------------------
    // 9. Inverse Reference Matrices
    // ---------------------------------------

    SkeletalMesh->GetRefBasesInvMatrix().Reset();
    SkeletalMesh->CalculateInvRefMatrices();

    // ---------------------------------------
    // 10. Rebuild Derived Data
    // ---------------------------------------

    SkeletalMesh->InvalidateDeriveDataCacheGUID();

    Skeleton->PostEditChange();
    SkeletalMesh->PostEditChange();

    FSkinnedAssetCompilingManager::Get()
        .FinishAllCompilation();

    // ---------------------------------------
    // 11. Validate After Modification
    // ---------------------------------------

    if (!ValidateSkeleton(
        SkeletalMesh,
        Skeleton))
    {
        UE_LOG(LogSkeletalMeshScaler, Error,
            TEXT("Scaled Skeleton Validation Failed"));

        return false;
    }

    // ---------------------------------------
    // 12. New Bounds
    // ---------------------------------------

    const FBoxSphereBounds NewBounds =
        SkeletalMesh->GetImportedBounds();

    const FVector NewSize =
        NewBounds.BoxExtent * 2.0;

    const FVector ExpectedSize =
        OriginalSize * ScaleFactor;

    UE_LOG(LogSkeletalMeshScaler, Log,
        TEXT("Original Size : %s"),
        *OriginalSize.ToString());

    UE_LOG(LogSkeletalMeshScaler, Log,
        TEXT("Expected Size : %s"),
        *ExpectedSize.ToString());

    UE_LOG(LogSkeletalMeshScaler, Log,
        TEXT("Scaled Size   : %s"),
        *NewSize.ToString());

    if (!NewSize.Equals(
        ExpectedSize,
        0.01))
    {
        UE_LOG(LogSkeletalMeshScaler, Error,
            TEXT("Scaled Bounds Validation Failed"));

        return false;
    }

    // ---------------------------------------
    // 13. Save Original Assets
    // ---------------------------------------

    if (!SaveAsset(SkeletalMesh))
        return false;

    if (!SaveAsset(Skeleton))
        return false;

    UE_LOG(LogSkeletalMeshScaler, Log,
        TEXT("================================"));

    UE_LOG(LogSkeletalMeshScaler, Log,
        TEXT("SkeletalMesh Scale Success"));

    UE_LOG(LogSkeletalMeshScaler, Log,
        TEXT("Scale Factor : %.6f"),
        ScaleFactor);

    UE_LOG(LogSkeletalMeshScaler, Log,
        TEXT("Bone Count : %d"),
        SkeletalMesh->GetRefSkeleton()
            .GetRawBoneNum());

    UE_LOG(LogSkeletalMeshScaler, Log,
        TEXT("LOD Count : %d"),
        NumLODs);

    UE_LOG(LogSkeletalMeshScaler, Log,
        TEXT("================================"));

    return true;
}

void FSkeletalMeshScaler::CommandScale(
    const TArray<FString>& Args)
{
    if (Args.Num() != 2)
    {
        UE_LOG(LogSkeletalMeshScaler, Warning,
            TEXT("Usage: SkeletalMeshScaler.Scale ")
            TEXT("SkeletalMeshPath ScaleFactor"));

        return;
    }

    double ScaleFactor = 0.0;

    if (!LexTryParseString(
        ScaleFactor,
        *Args[1]))
    {
        UE_LOG(LogSkeletalMeshScaler, Error,
            TEXT("Invalid Scale Factor : %s"),
            *Args[1]);

        return;
    }

    USkeletalMesh* SkeletalMesh =
        LoadObject<USkeletalMesh>(
            nullptr,
            *Args[0]
        );

    if (!IsValid(SkeletalMesh))
    {
        UE_LOG(LogSkeletalMeshScaler, Error,
            TEXT("SkeletalMesh Load Failed : %s"),
            *Args[0]);

        return;
    }

    if (!Scale(
        SkeletalMesh,
        ScaleFactor))
    {
        UE_LOG(LogSkeletalMeshScaler, Error,
            TEXT("SkeletalMesh Scale Command Failed"));

        return;
    }
}