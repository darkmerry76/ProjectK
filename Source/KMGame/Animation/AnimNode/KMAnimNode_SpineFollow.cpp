#include "KMAnimNode_SpineFollow.h"

#include "Algo/Reverse.h"
#include "Animation/AnimInstanceProxy.h"
#include "Math/RotationMatrix.h"
#include "Animation/AnimInstance.h"
#include "Components/SkeletalMeshComponent.h"
#include "GameFramework/Actor.h"
#include "Component/KMSegmentMoverComponent.h"

namespace KMSpineFollowConstants
{
    constexpr float MaxPendingDeltaTime = 0.25f;
    constexpr double TeleportDistance = 500.0;
    constexpr double BodyBlendTime = 0.1;
    constexpr double CriticalResponse95 = 4.743864518;

    constexpr double FloorNormalDot = 0.9999;
    constexpr double RotationConvergenceDot = 0.999999;
    constexpr double PerpendicularAxisDot = 0.9;
    constexpr double MaxSurfaceNormalBlendDistance = 200.0;
    constexpr double ProjectedUpFallbackMagnitude = 0.05;
    constexpr double ProjectedUpFullMagnitude = 0.25;
    constexpr double ProjectedUpBlendRange = 0.20;

    constexpr double OverlapReleaseDistance = 5.0;
    constexpr double OverlapReleaseRadiusRatio = 0.1;
    constexpr double OverlapSurfaceNormalDot = 0.7;
    constexpr double OverlapMinNormalScale = 0.5;
    constexpr double OverlapRampMinRadiusRatio = 0.5;
    constexpr double OverlapRampHeightScale = 2.0;
    constexpr double OverlapMinAppliedHeight = 0.01;
    constexpr double OverlapLengthTolerance = 0.01;
    constexpr double OverlapMaxShiftRatio = 0.25;
    constexpr int32 OverlapRelaxationIterations = 6;
    constexpr int32 OverlapBlockSize = 8;
}

namespace
{
    bool IsNonFloorNormal(const FVector& normal)
    {
        return FVector::DotProduct(normal, FVector::UpVector) < KMSpineFollowConstants::FloorNormalDot;
    }

    double SmoothStep01(double value)
    {
        return value * value * (3.0 - 2.0 * value);
    }

    FQuat RemapRotation(const FQuat& rotation, const FVector& sourceForward, const FVector& sourceUp, const FVector& targetForward, const FVector& targetUp)
    {
        const FQuat sourceFrame(FRotationMatrix::MakeFromXZ(sourceForward, sourceUp));
        const FQuat targetFrame(FRotationMatrix::MakeFromXZ(targetForward, targetUp));
        return targetFrame * sourceFrame.Inverse() * rotation;
    }
}

void FKMAnimNode_SpineFollow::NormalizeUp(const FVector& normal, const FVector& fallback, FVector& outNormal) const
{
    outNormal = normal;

    if (outNormal.ContainsNaN() || !outNormal.Normalize())
    {
        outNormal = fallback;
    }
}

FVector FKMAnimNode_SpineFollow::Perpendicular(const FVector& direction) const
{
    const FVector axis = FMath::Abs(direction.Z) < KMSpineFollowConstants::PerpendicularAxisDot ? FVector::UpVector : FVector::ForwardVector;
    return FVector::VectorPlaneProject(axis, direction).GetSafeNormal();
}

FVector FKMAnimNode_SpineFollow::InterpolateNormal(const FVector& from, const FVector& to, const FVector& tangent, double alpha) const
{
    const double dot = FMath::Clamp(FVector::DotProduct(from, to), -1.0, 1.0);
    FVector axis = FVector::CrossProduct(from, to).GetSafeNormal();

    if (axis.IsNearlyZero())
    {
        if (dot >= 0.0)
        {
            return from;
        }

        axis = FVector::VectorPlaneProject(tangent, from).GetSafeNormal();
        if (axis.IsNearlyZero())
        {
            axis = Perpendicular(from);
        }
    }

    return FQuat(axis, FMath::Acos(dot) * alpha).RotateVector(from).GetSafeNormal();
}

FTransform FKMAnimNode_SpineFollow::ReferenceComponentTransform(FCompactPoseBoneIndex boneIndex, const FBoneContainer& requiredBones) const
{
    FTransform result = requiredBones.GetRefPoseTransform(boneIndex);
    FCompactPoseBoneIndex parent = requiredBones.GetParentBoneIndex(boneIndex);
    while (parent.GetInt() != INDEX_NONE)
    {
        result = result * requiredBones.GetRefPoseTransform(parent);
        parent = requiredBones.GetParentBoneIndex(parent);
    }
    return result;
}

void FKMAnimNode_SpineFollow::Initialize_AnyThread(const FAnimationInitializeContext& context)
{
    FAnimNode_SkeletalControlBase::Initialize_AnyThread(context);

    PendingDeltaTime = 0.0f;
    ExternalWavePhase = 0.0;
    bIsHeadPositionValid = false;
    PreviousExternalHeadPosition = FVector::ZeroVector;
    bIsExternalSurfacePath = false;
    bIsExternalSurfaceHeadActive = false;
    ResetSelfOverlap();

    for (FKMSpineFollowChainRuntime& runtime : RuntimeChains)
    {
        runtime.ResetPath();
    }
}

void FKMAnimNode_SpineFollow::UpdateInternal(const FAnimationUpdateContext& context)
{
    FAnimNode_SkeletalControlBase::UpdateInternal(context);
    PendingDeltaTime = FMath::Min(KMSpineFollowConstants::MaxPendingDeltaTime, PendingDeltaTime + FMath::Max(0.0f, context.GetDeltaTime()));
}

bool FKMAnimNode_SpineFollow::BuildChain(FKMSpineFollowChain& chain, FKMSpineFollowChainRuntime& runtime, const FBoneContainer& requiredBones)
{
    chain.StartBone.Initialize(requiredBones);
    chain.EndBone.Initialize(requiredBones);

    if (!chain.StartBone.IsValidToEvaluate(requiredBones) || !chain.EndBone.IsValidToEvaluate(requiredBones))
    {
        return false;
    }

    const FCompactPoseBoneIndex startIndex = chain.StartBone.GetCompactPoseIndex(requiredBones);
    FCompactPoseBoneIndex currentIndex = chain.EndBone.GetCompactPoseIndex(requiredBones);

    while (currentIndex.GetInt() != INDEX_NONE)
    {
        runtime.BoneIndices.Add(currentIndex);

        if (currentIndex == startIndex)
        {
            break;
        }

        currentIndex = requiredBones.GetParentBoneIndex(currentIndex);
    }

    if (currentIndex != startIndex || runtime.BoneIndices.Num() < 2)
    {
        return false;
    }

    Algo::Reverse(runtime.BoneIndices);

    FVector referenceUp;
    NormalizeUp(chain.ReferenceUp, FVector::UpVector, referenceUp);
    runtime.LocalUpDirections.Reserve(runtime.BoneIndices.Num());
    for (int32 index = 0; index < runtime.BoneIndices.Num(); ++index)
    {
        const FTransform reference = ReferenceComponentTransform(runtime.BoneIndices[index], requiredBones);
        FVector up = referenceUp;
        if (index + 1 < runtime.BoneIndices.Num())
        {
            const FTransform child = ReferenceComponentTransform(runtime.BoneIndices[index + 1], requiredBones);
            const FVector direction = (child.GetTranslation() - reference.GetTranslation()).GetSafeNormal();
            if (!direction.IsNearlyZero())
            {
                up = FVector::VectorPlaneProject(up, direction).GetSafeNormal();
                if (up.IsNearlyZero())
                {
                    up = Perpendicular(direction);
                }
            }
        }
        runtime.LocalUpDirections.Add(reference.InverseTransformVectorNoScale(up).GetSafeNormal());
    }

    const int32 count = runtime.BoneIndices.Num();
    runtime.InputTransforms.Reserve(count);
    runtime.InputWorldPositions.Reserve(count);
    runtime.InputLinkLengths.Reserve(count);
    return true;
}

void FKMAnimNode_SpineFollow::InitializeBoneReferences(const FBoneContainer& requiredBones)
{
    RuntimeChains.Reset();
    RuntimeChains.SetNum(Chains.Num());
    ResetSelfOverlap();

    TSet<int32> usedBones;
    TSet<int32> parentBones;

    for (int32 chainIndex = 0; chainIndex < Chains.Num(); ++chainIndex)
    {
        FKMSpineFollowChainRuntime& runtime = RuntimeChains[chainIndex];

        if (!BuildChain(Chains[chainIndex], runtime, requiredBones))
        {
            runtime = FKMSpineFollowChainRuntime();
            continue;
        }

        bool bConflict = false;

        for (const FCompactPoseBoneIndex boneIndex : runtime.BoneIndices)
        {
            if (usedBones.Contains(boneIndex.GetInt()) || parentBones.Contains(boneIndex.GetInt()))
            {
                bConflict = true;
                break;
            }
        }

        TArray<int32> ancestors;
        FCompactPoseBoneIndex parentIndex = requiredBones.GetParentBoneIndex(runtime.BoneIndices[0]);

        while (parentIndex.GetInt() != INDEX_NONE)
        {
            if (usedBones.Contains(parentIndex.GetInt()))
            {
                bConflict = true;
                break;
            }

            ancestors.Add(parentIndex.GetInt());
            parentIndex = requiredBones.GetParentBoneIndex(parentIndex);
        }

        if (bConflict)
        {
            runtime = FKMSpineFollowChainRuntime();
            continue;
        }

        for (const FCompactPoseBoneIndex boneIndex : runtime.BoneIndices)
        {
            usedBones.Add(boneIndex.GetInt());
        }

        for (const int32 ancestor : ancestors)
        {
            parentBones.Add(ancestor);
        }
    }
}

bool FKMAnimNode_SpineFollow::IsValidToEvaluate(const USkeleton* skeleton, const FBoneContainer& requiredBones)
{
    for (const FKMSpineFollowChainRuntime& runtime : RuntimeChains)
    {
        if (runtime.BoneIndices.Num() >= 2)
        {
            return true;
        }
    }

    return false;
}

bool FKMAnimNode_SpineFollow::HasPreUpdate() const
{
    return true;
}

void FKMAnimNode_SpineFollow::PreUpdate(const UAnimInstance* animInstance)
{
    FAnimNode_SkeletalControlBase::PreUpdate(animInstance);
    ExternalHistory.Reset();
    ExternalArcLengths.Reset();
    ExternalNormalIntegrals.Reset();
    bIsExternalSurfacePath = false;
    bIsExternalSurfaceHeadActive = false;

    const USkeletalMeshComponent* mesh = animInstance ? animInstance->GetSkelMeshComponent() : nullptr;
    const AActor* owner = mesh ? mesh->GetOwner() : nullptr;
    const UKMSegmentMoverComponent* mover = owner ? owner->FindComponentByClass<UKMSegmentMoverComponent>() : nullptr;

    if (!mover || !mover->HasHeadPath())
    {
        return;
    }

    bIsExternalSurfaceHeadActive = mover->IsSurfaceMovementActive();
    bIsExternalSurfacePath = bIsExternalSurfaceHeadActive;
    const TArray<FKMSegmentPathPoint> history = mover->GetHeadPathHistory();
    NormalizeUp(mover->GetHeadWorldDirection(), FVector::ForwardVector, ExternalHeadDirection);
    ExternalHistory.Reserve(history.Num());
    for (const FKMSegmentPathPoint& point : history)
    {
        if (point.Position.ContainsNaN())
        {
            ExternalHistory.Reset();
            bIsExternalSurfacePath = false;
            bIsExternalSurfaceHeadActive = false;
            return;
        }
        FVector normal;
        NormalizeUp(point.Normal, FVector::UpVector, normal);
        if (IsNonFloorNormal(normal))
        {
            bIsExternalSurfacePath = true;
        }
        ExternalHistory.Add({point.Position, normal});
    }

    if (!ExternalHistory.IsEmpty() && IsNonFloorNormal(ExternalHistory.Last().Normal))
    {
        bIsExternalSurfaceHeadActive = true;
    }

    if (bIsExternalSurfacePath && SurfaceNormalBlendDistance > UE_SMALL_NUMBER)
    {
        BuildExternalSurfaceNormalIntegral();
    }
}

void FKMAnimNode_SpineFollow::BuildExternalSurfaceNormalIntegral()
{
    const int32 count = ExternalHistory.Num();
    ExternalArcLengths.SetNumUninitialized(count);
    ExternalNormalIntegrals.SetNumUninitialized(count);
    if (count == 0)
    {
        return;
    }
    ExternalArcLengths[0] = 0.0;
    ExternalNormalIntegrals[0] = FVector::ZeroVector;
    for (int32 index = 1; index < count; ++index)
    {
        const auto& older = ExternalHistory[index - 1];
        const auto& newer = ExternalHistory[index];
        const double length = FVector::Dist(older.Position, newer.Position);
        ExternalArcLengths[index] = ExternalArcLengths[index - 1] + length;
        ExternalNormalIntegrals[index] = ExternalNormalIntegrals[index - 1] + (older.Normal + newer.Normal) * (0.5 * length);
    }
}

FVector FKMAnimNode_SpineFollow::EvaluateExternalNormalIntegral(double distance) const
{
    if (ExternalArcLengths.IsEmpty())
    {
        return FVector::ZeroVector;
    }

    if (distance <= 0.0)
    {
        return ExternalHistory[0].Normal * distance;
    }
    const double total = ExternalArcLengths.Last();
    if (distance >= total)
    {
        return ExternalNormalIntegrals.Last() + ExternalHistory.Last().Normal * (distance - total);
    }

    int32 lower = 0;
    int32 upper = ExternalArcLengths.Num() - 1;
    while (upper - lower > 1)
    {
        const int32 middle = lower + (upper - lower) / 2;
        if (ExternalArcLengths[middle] <= distance)
        {
            lower = middle;
        }
        else
        {
            upper = middle;
        }
    }

    const double segmentLength = ExternalArcLengths[upper] - ExternalArcLengths[lower];
    if (segmentLength <= UE_SMALL_NUMBER)
    {
        return ExternalNormalIntegrals[lower];
    }
    const double span = distance - ExternalArcLengths[lower];
    const double alpha = FMath::Clamp(span / segmentLength, 0.0, 1.0);
    const FVector& a = ExternalHistory[lower].Normal;
    const FVector& b = ExternalHistory[upper].Normal;
    return ExternalNormalIntegrals[lower] + a * span + (b - a) * (0.5 * span * alpha);
}

FVector FKMAnimNode_SpineFollow::GetBlendedExternalSurfaceNormal(double distanceFromHead, const FVector& fallback) const
{
    const double radius = FMath::Clamp(static_cast<double>(SurfaceNormalBlendDistance), 0.0, KMSpineFollowConstants::MaxSurfaceNormalBlendDistance);
    if (radius <= UE_SMALL_NUMBER || ExternalArcLengths.Num() < 2
        || ExternalNormalIntegrals.Num() != ExternalArcLengths.Num())
    {
        return fallback;
    }
    const double center = ExternalArcLengths.Last() - distanceFromHead;
    const FVector integral = EvaluateExternalNormalIntegral(center + radius) - EvaluateExternalNormalIntegral(center - radius);
    const FVector blended = (integral / (2.0 * radius)).GetSafeNormal(UE_SMALL_NUMBER, fallback);

    return FVector::DotProduct(blended, fallback) >= 0.0 ? blended : fallback;
}

FVector FKMAnimNode_SpineFollow::ResolveSurfaceRotationUp(const FVector& forward,
    const FVector& normal, const FVector& stableUp, const FVector& adjacentNormal) const
{
    const FVector projected = FVector::VectorPlaneProject(normal, forward);
    const double magnitude = projected.Size();
    const FVector desired = projected.GetSafeNormal();

    FVector fallback = FVector::VectorPlaneProject(stableUp, forward).GetSafeNormal();
    if (fallback.IsNearlyZero())
    {
        fallback = FVector::VectorPlaneProject(adjacentNormal, forward).GetSafeNormal();
    }
    if (fallback.IsNearlyZero())
    {
        fallback = Perpendicular(forward);
    }
    if (magnitude >= KMSpineFollowConstants::ProjectedUpFullMagnitude)
    {
        return desired;
    }
    if (magnitude <= KMSpineFollowConstants::ProjectedUpFallbackMagnitude || desired.IsNearlyZero())
    {
        return fallback;
    }
    const double t = FMath::Clamp((magnitude - KMSpineFollowConstants::ProjectedUpFallbackMagnitude) / KMSpineFollowConstants::ProjectedUpBlendRange, 0.0, 1.0);
    const double alpha = SmoothStep01(t);
    return InterpolateNormal(fallback, desired, forward, alpha);
}

FQuat FKMAnimNode_SpineFollow::LimitExternalHeadRotation(FKMSpineFollowChainRuntime& runtime, const FQuat& desiredWorld,
    const FVector& positionWorld, float deltaTime, bool bSurfaceRotation) const
{
    FQuat result = desiredWorld.GetNormalized();
    const double turnSpeed = FMath::Max(0.0, static_cast<double>(SurfaceHeadTurnSpeed));
    if (bSurfaceRotation && runtime.bIsHeadRotationValid
        && FVector::Dist(positionWorld, runtime.ExternalSurfaceHeadWorldPosition) <= KMSpineFollowConstants::TeleportDistance
        && !ResetPath && turnSpeed > UE_SMALL_NUMBER)
    {
        const FQuat& previous = runtime.ExternalSurfaceHeadWorldRotation;
        const double dot = FMath::Clamp(FMath::Abs(previous | result), 0.0, 1.0);
        const double angle = 2.0 * FMath::Acos(dot);
        const double maxAngle = FMath::DegreesToRadians(turnSpeed) * FMath::Max(0.0, static_cast<double>(deltaTime));
        if (angle > UE_SMALL_NUMBER)
        {
            result = FQuat::Slerp(previous, result, FMath::Clamp(maxAngle / angle, 0.0, 1.0)).GetNormalized();
        }
    }
    runtime.ExternalSurfaceHeadWorldRotation = result;
    runtime.ExternalSurfaceHeadWorldPosition = positionWorld;
    runtime.bIsHeadRotationValid = true;
    return result;
}

FVector FKMAnimNode_SpineFollow::LimitExternalJointPosition(const FVector& parent, const FVector& targetDirection,
    const FVector& previousPosition, const FVector& up, double length, double maxStep) const
{
    const FVector target = parent + targetDirection * length;
    if (FVector::DistSquared(target, previousPosition) <= FMath::Square(maxStep))
    {
        return target;
    }

    const FVector offset = previousPosition - parent;
    const double distance = offset.Size();
    if (distance <= UE_SMALL_NUMBER || length <= UE_SMALL_NUMBER)
    {
        return target;
    }

    const FVector nearestDirection = offset / distance;
    const double minimumStep = FMath::Abs(distance - length);
    const double allowedStep = FMath::Max(maxStep, minimumStep);
    const double angleLimit = FMath::Acos(FMath::Clamp(1.0 - (FMath::Square(allowedStep) - FMath::Square(minimumStep)) / (2.0 * distance * length), -1.0, 1.0));
    const double targetAngle = FMath::Acos(FMath::Clamp(FVector::DotProduct(nearestDirection, targetDirection), -1.0, 1.0));
    if (targetAngle <= angleLimit)
    {
        return target;
    }

    FVector axis = FVector::CrossProduct(nearestDirection, targetDirection).GetSafeNormal();
    if (axis.IsNearlyZero())
    {
        axis = FVector::VectorPlaneProject(up, nearestDirection).GetSafeNormal();
        if (axis.IsNearlyZero())
        {
            axis = Perpendicular(nearestDirection);
        }
    }

    return parent + FQuat(axis, angleLimit).RotateVector(nearestDirection) * length;
}

FQuat FKMAnimNode_SpineFollow::BlendExternalLinkFrame(FKMSpineFollowLinkRuntime& runtime,
    const FVector& direction, const FVector& normal, const FVector& adjacentNormal, bool bSurface, double decay, double springStep) const
{
    const bool bBlend = runtime.bIsValid && (bSurface || runtime.bIsPreviousSurface || runtime.bIsBlending);
    const FVector stableUp = runtime.bIsValid ? runtime.WorldFrame.GetAxisZ() : normal;
    const FVector up = ResolveSurfaceRotationUp(direction, normal, stableUp, adjacentNormal);
    const FQuat target = FQuat(FRotationMatrix::MakeFromXZ(direction, up)).GetNormalized();

    FQuat result = target;
    FQuat intermediate = target;
    if (bBlend)
    {
        const double stepWeight = springStep / (1.0 + springStep);
        const double responseWeight = FMath::Clamp((1.0 + springStep) * decay, 0.0, 1.0);
        const FQuat continuation = FQuat::Slerp(runtime.WorldFrame, runtime.IntermediateWorldFrame, stepWeight).GetNormalized();

        result = FQuat::Slerp(target, continuation, responseWeight).GetNormalized();
        intermediate = FQuat::Slerp(target, runtime.IntermediateWorldFrame, decay).GetNormalized();
    }

    runtime.bIsBlending = bBlend
        && (FMath::Abs(result | target) < KMSpineFollowConstants::RotationConvergenceDot || FMath::Abs(intermediate | target) < KMSpineFollowConstants::RotationConvergenceDot);
    if (!runtime.bIsBlending)
    {
        result = target;
        intermediate = target;
    }

    runtime.WorldFrame = result;
    runtime.IntermediateWorldFrame = intermediate;
    runtime.bIsPreviousSurface = bSurface;
    runtime.bIsValid = true;
    return result;
}

struct FKMAnimNode_SpineFollow::FExternalPathCursor
{
    const FKMAnimNode_SpineFollow& Node;
    const TArray<FKMSpineFollowPathPoint>& Points;
    int32 OlderIndex;
    FVector Position;
    FVector Normal;
    FVector Backward;
    double ArcDistanceFromHead = 0.0;

    FExternalPathCursor(const FKMAnimNode_SpineFollow& node, const TArray<FKMSpineFollowPathPoint>& points, const FVector& forward)
        : Node(node), Points(points), OlderIndex(points.Num() - 2), Position(points.Last().Position), Normal(points.Last().Normal),
          Backward(-forward.GetSafeNormal())
    {
    }

    void Advance(double length)
    {
        double remaining = length;
        while (remaining > UE_SMALL_NUMBER && OlderIndex >= 0)
        {
            const FKMSpineFollowPathPoint& older = Points[OlderIndex];
            const FVector segment = older.Position - Position;
            const double segmentLength = segment.Size();
            if (segmentLength <= UE_SMALL_NUMBER)
            {
                Position = older.Position;
                Normal = older.Normal;
                --OlderIndex;
                continue;
            }

            Backward = segment / segmentLength;
            const double step = FMath::Min(remaining, segmentLength);
            Normal = Node.InterpolateNormal(Normal, older.Normal, Backward, step / segmentLength);
            Position += Backward * step;
            ArcDistanceFromHead += step;
            remaining -= step;
            if (step >= segmentLength)
            {
                Position = older.Position;
                Normal = older.Normal;
                --OlderIndex;
            }
        }

        if (remaining > UE_SMALL_NUMBER)
        {
            Position += Backward.GetSafeNormal(UE_SMALL_NUMBER, -FVector::ForwardVector) * remaining;
            ArcDistanceFromHead += remaining;
        }
    }
};

namespace
{
    void FindOverlapSegmentParameters(const FVector& a0, const FVector& a1, const FVector& b0, const FVector& b1, double& outA, double& outB)
    {
        const FVector u = a1 - a0;
        const FVector v = b1 - b0;
        const FVector r = a0 - b0;
        const double a = u.SizeSquared();
        const double e = v.SizeSquared();
        const double f = FVector::DotProduct(v, r);
        outA = 0.0;
        outB = 0.0;

        if (a <= UE_SMALL_NUMBER && e <= UE_SMALL_NUMBER)
        {
            return;
        }
        if (a <= UE_SMALL_NUMBER)
        {
            outB = FMath::Clamp(f / e, 0.0, 1.0);
            return;
        }
        const double c = FVector::DotProduct(u, r);
        if (e <= UE_SMALL_NUMBER)
        {
            outA = FMath::Clamp(-c / a, 0.0, 1.0);
            return;
        }

        const double b = FVector::DotProduct(u, v);
        const double denom = a * e - b * b;
        if (denom > UE_SMALL_NUMBER * a * e)
        {
            outA = FMath::Clamp((b * f - c * e) / denom, 0.0, 1.0);
        }
        outB = (b * outA + f) / e;
        if (outB < 0.0)
        {
            outB = 0.0;
            outA = FMath::Clamp(-c / a, 0.0, 1.0);
        }
        else if (outB > 1.0)
        {
            outB = 1.0;
            outA = FMath::Clamp((b - c) / a, 0.0, 1.0);
        }
    }

    double OverlapRamp(double distance, double range)
    {
        const double x = FMath::Clamp(distance / FMath::Max(static_cast<double>(UE_SMALL_NUMBER), range), 0.0, 1.0);
        return 1.0 - SmoothStep01(x);
    }
}

void FKMAnimNode_SpineFollow::ResetSelfOverlap()
{
    SelfOverlapHeights.Reset();
    SelfOverlapContacts.Reset();
    OverlapScratch.NextContacts.Reset();
    OverlapScratch.NextHeights.Reset();
}

void FKMAnimNode_SpineFollow::ResolveSelfOverlap(const FTransform& componentTransform,
    float deltaTime, const TArray<FSelfOverlapJoint>& joints, TArray<FBoneTransform>& outBoneTransforms)
{
    using namespace KMSpineFollowConstants;

    const int32 count = joints.Num();
    if (!bIsSelfOverlapEnabled || count < 4)
    {
        ResetSelfOverlap();
        return;
    }

    const double radius = FMath::Max(1.0, static_cast<double>(BodyRadius));
    const double diameter = 2.0 * radius;
    const double clearance = diameter + FMath::Max(0.0, static_cast<double>(OverlapClearance));
    const double blendDistance = FMath::Max(1.0, static_cast<double>(OverlapBlendDistance));

    const double releaseDistance = diameter + FMath::Min(OverlapReleaseDistance, radius * OverlapReleaseRadiusRatio);
    const double releaseSquared = FMath::Square(releaseDistance);
    const double clearanceSquared = FMath::Square(clearance);
    auto& nextContacts = OverlapScratch.NextContacts;
    auto& base = OverlapScratch.Base;
    auto& normals = OverlapScratch.Normals;
    auto& arc = OverlapScratch.Arc;
    auto& desiredHeights = OverlapScratch.DesiredHeights;
    nextContacts.Reset();
    base.SetNumUninitialized(count, EAllowShrinking::No);
    normals.SetNumUninitialized(count, EAllowShrinking::No);
    arc.SetNumUninitialized(count, EAllowShrinking::No);
    desiredHeights.SetNumUninitialized(count, EAllowShrinking::No);
    arc[0] = 0.0;

    for (int32 index = 0; index < count; ++index)
    {
        if (!outBoneTransforms.IsValidIndex(joints[index].OutputIndex))
        {
            ResetSelfOverlap();
            return;
        }
        base[index] = componentTransform.TransformPosition(outBoneTransforms[joints[index].OutputIndex].Transform.GetTranslation());
        if (base[index].ContainsNaN())
        {
            ResetSelfOverlap();
            return;
        }
        normals[index] = joints[index].WorldNormal.GetSafeNormal(UE_SMALL_NUMBER, FVector::UpVector);
        desiredHeights[index] = 0.0;
        if (index > 0)
        {
            arc[index] = arc[index - 1] + FVector::Dist(base[index - 1], base[index]);
        }
    }

    auto& segments = OverlapScratch.Segments;
    auto& blockBounds = OverlapScratch.BlockBounds;
    const int32 segmentCount = count - 1;
    segments.SetNumUninitialized(segmentCount, EAllowShrinking::No);
    blockBounds.SetNumUninitialized((segmentCount - 1) / OverlapBlockSize + 1, EAllowShrinking::No);
    for (int32 index = 0; index < segmentCount; ++index)
    {
        FSelfOverlapSegment& segment = segments[index];
        segment.Midpoint = (base[index] + base[index + 1]) * 0.5;
        segment.Up = (normals[index] + normals[index + 1]).GetSafeNormal();
        segment.bIsValid = joints[index].bIsNextSegmentValid && !segment.Up.IsNearlyZero()
            && FVector::DistSquared(base[index], base[index + 1]) > UE_SMALL_NUMBER;
        FBox& bounds = blockBounds[index / OverlapBlockSize];
        if (index % OverlapBlockSize == 0)
        {
            bounds = FBox(ForceInit);
            bounds += base[index];
        }
        bounds += base[index + 1];
    }

    bool bHasDesiredLift = false;
    for (int32 i = count - 4; i >= 0; --i)
    {
        const FSelfOverlapSegment& upper = segments[i];
        if (!upper.bIsValid)
        {
            continue;
        }

        const FVector& up = upper.Up;
        FBox queryBounds(ForceInit);
        queryBounds += base[i];
        queryBounds += base[i + 1];
        queryBounds = queryBounds.ExpandBy(releaseDistance + UE_KINDA_SMALL_NUMBER);
        const double upperLength = arc[i + 1] - arc[i];
        const int32 upperKey = outBoneTransforms[joints[i].OutputIndex].BoneIndex.GetInt();
        for (int32 j = i + 2; j < segmentCount; ++j)
        {
            if (j == i + 2 || j % OverlapBlockSize == 0)
            {
                const int32 blockIndex = j / OverlapBlockSize;
                if (!queryBounds.Intersect(blockBounds[blockIndex]))
                {
                    j = (blockIndex + 1) * OverlapBlockSize - 1;
                    continue;
                }
            }
            const FSelfOverlapSegment& lower = segments[j];
            if (!lower.bIsValid || arc[j] - arc[i + 1] < clearance)
            {
                continue;
            }
            const double reach = (upperLength + arc[j + 1] - arc[j]) * 0.5 + releaseDistance;
            if (FVector::DistSquared(upper.Midpoint, lower.Midpoint) > FMath::Square(reach)
                || FVector::DotProduct(up, lower.Up) < OverlapSurfaceNormalDot)
            {
                continue;
            }

            double contactA = 0.0;
            double contactB = 0.0;
            FindOverlapSegmentParameters(base[i], base[i + 1], base[j], base[j + 1], contactA, contactB);
            const double distance3D = FVector::Dist(FMath::Lerp(base[i], base[i + 1], contactA), FMath::Lerp(base[j], base[j + 1], contactB));
            if (distance3D > releaseDistance)
            {
                continue;
            }
            const int32 lowerKey = outBoneTransforms[joints[j].OutputIndex].BoneIndex.GetInt();
            if (distance3D >= diameter && !SelfOverlapContacts.ContainsByPredicate(
                [upperKey, lowerKey](const FSelfOverlapContact& oldContact)
                {
                    return oldContact.Matches(upperKey, lowerKey);
                }))
            {
                continue;
            }

            const FVector lowerA = base[j] + normals[j] * desiredHeights[j];
            const FVector lowerB = base[j + 1] + normals[j + 1] * desiredHeights[j + 1];
            const FVector origin = base[i];
            const FVector a1 = FVector::VectorPlaneProject(base[i + 1] - origin, up);
            const FVector b0 = FVector::VectorPlaneProject(lowerA - origin, up);
            const FVector b1 = FVector::VectorPlaneProject(lowerB - origin, up);
            double tA = 0.0;
            double tB = 0.0;
            FindOverlapSegmentParameters(FVector::ZeroVector, a1, b0, b1, tA, tB);

            if (FVector::DistSquared(FMath::Lerp(base[i], base[i + 1], tA),
                FMath::Lerp(base[j], base[j + 1], tB)) > releaseSquared)
            {
                tA = contactA;
                tB = contactB;
            }

            const FVector delta = FMath::Lerp(base[i], base[i + 1], tA) - FMath::Lerp(lowerA, lowerB, tB);
            const double planarDistance = FVector::VectorPlaneProject(delta, up).Size();
            double height = 0.0;
            if (planarDistance < clearance)
            {
                const double requiredSeparation = FMath::Sqrt(FMath::Max(0.0, clearanceSquared - FMath::Square(planarDistance)));
                const double normalScale = FMath::Max(OverlapMinNormalScale, FMath::Min(
                    FVector::DotProduct(normals[i], up), FVector::DotProduct(normals[i + 1], up)));
                height = FMath::Max(0.0, (requiredSeparation - FVector::DotProduct(delta, up)) / normalScale);
            }

            if (height > UE_SMALL_NUMBER)
            {
                bHasDesiredLift = true;
                const double localRange = FMath::Min(blendDistance, FMath::Max(radius * OverlapRampMinRadiusRatio, height * OverlapRampHeightScale));
                const double rearRange = FMath::Min(localRange, arc[j] - arc[i + 1]);

                for (int32 k = i; k >= 0; --k)
                {
                    const double distance = arc[i] - arc[k];
                    if (distance >= localRange)
                    {
                        break;
                    }
                    desiredHeights[k] = FMath::Max(desiredHeights[k], height * OverlapRamp(distance, localRange));
                }
                for (int32 k = i + 1; k < j; ++k)
                {
                    const double distance = arc[k] - arc[i + 1];
                    if (distance >= rearRange)
                    {
                        break;
                    }
                    desiredHeights[k] = FMath::Max(desiredHeights[k], height * OverlapRamp(distance, rearRange));
                }
            }
            nextContacts.Add({upperKey, lowerKey});
        }
    }
    Swap(SelfOverlapContacts, nextContacts);
    if (!bHasDesiredLift && SelfOverlapHeights.IsEmpty())
    {
        return;
    }

    const double response = FMath::Max(0.0, static_cast<double>(OverlapResponseSpeed));
    const double alpha = response <= UE_SMALL_NUMBER ? 1.0 : 1.0 - FMath::Exp(-response * FMath::Max(0.0, static_cast<double>(deltaTime)));
    auto& appliedHeights = OverlapScratch.AppliedHeights;
    auto& lifted = OverlapScratch.Lifted;
    auto& corrected = OverlapScratch.Corrected;
    auto& nextHeights = OverlapScratch.NextHeights;
    appliedHeights.SetNumUninitialized(count, EAllowShrinking::No);
    lifted.SetNumUninitialized(count, EAllowShrinking::No);
    corrected.SetNumUninitialized(count, EAllowShrinking::No);
    nextHeights.Reset();
    bool bHasLift = false;
    for (int32 index = 0; index < count; ++index)
    {
        const int32 boneKey = outBoneTransforms[joints[index].OutputIndex].BoneIndex.GetInt();
        double height = FMath::Lerp(SelfOverlapHeights.FindRef(boneKey), desiredHeights[index], alpha);
        if (height < OverlapMinAppliedHeight)
        {
            height = 0.0;
        }
        else
        {
            nextHeights.Add(boneKey, height);
            bHasLift = true;
        }
        appliedHeights[index] = height;
        lifted[index] = base[index] + normals[index] * height;
        corrected[index] = lifted[index];
    }
    Swap(SelfOverlapHeights, nextHeights);
    if (!bHasLift)
    {
        return;
    }

    const double maxShift = radius * OverlapMaxShiftRatio;
    for (int32 iteration = 0; iteration < OverlapRelaxationIterations; ++iteration)
    {
        for (int32 step = 0; step + 1 < count; ++step)
        {
            const int32 i = iteration % 2 == 0 ? step : count - 2 - step;
            const int32 j = i + 1;
            if (appliedHeights[i] <= 0.0 && appliedHeights[j] <= 0.0)
            {
                continue;
            }
            const FVector delta = corrected[j] - corrected[i];
            const double length = delta.Size();
            const double rest = arc[j] - arc[i];
            if (rest <= UE_SMALL_NUMBER || length <= UE_SMALL_NUMBER
                || FMath::Abs(length - rest) <= OverlapLengthTolerance)
            {
                continue;
            }
            const FVector direction = delta / length;
            const FVector gradA = appliedHeights[i] > 0.0 ? FVector::VectorPlaneProject(direction, normals[i]) : FVector::ZeroVector;
            const FVector gradB = appliedHeights[j] > 0.0 ? FVector::VectorPlaneProject(direction, normals[j]) : FVector::ZeroVector;
            const double weight = gradA.SizeSquared() + gradB.SizeSquared();
            if (weight > UE_SMALL_NUMBER)
            {
                const double correction = FMath::Clamp((length - rest) / weight, -maxShift, maxShift);
                corrected[i] = lifted[i] + (corrected[i] - lifted[i] + gradA * correction).GetClampedToMaxSize(maxShift);
                corrected[j] = lifted[j] + (corrected[j] - lifted[j] - gradB * correction).GetClampedToMaxSize(maxShift);
            }
        }
    }

    for (int32 index = 0; index < count; ++index)
    {
        const FSelfOverlapJoint& joint = joints[index];
        FBoneTransform& bone = outBoneTransforms[joint.OutputIndex];
        FQuat rotationDelta = FQuat::Identity;
        if (joints.IsValidIndex(joint.RotationNeighbor))
        {
            const int32 neighbor = joint.RotationNeighbor;
            const FVector from = componentTransform.InverseTransformVector(base[neighbor] - base[index]).GetSafeNormal();
            const FVector to = componentTransform.InverseTransformVector(corrected[neighbor] - corrected[index]).GetSafeNormal();
            if (!from.IsNearlyZero() && !to.IsNearlyZero())
            {
                rotationDelta = FQuat::FindBetweenNormals(from, to);
            }
        }
        bone.Transform.SetTranslation(componentTransform.InverseTransformPosition(corrected[index]));
        bone.Transform.SetRotation((rotationDelta * bone.Transform.GetRotation()).GetNormalized());
    }
}

struct FKMAnimNode_SpineFollow::FExternalSolveContext
{
    const FKMAnimNode_SpineFollow& Node;
    const FTransform& ComponentTransform;
    const float DeltaTime;
    const int32 FrontIndex;
    const int32 RearIndex;
    FExternalPathCursor Cursor;

    bool bIsLinkResetRequired = false;
    double BodySpringStep = 0.0;
    double BodySpringDecay = 1.0;
    double CorrectionStep = 0.0;
    double MaxBodyStep = 0.0;
    bool bIsPreviousBodyJointValid = false;
    FVector PreviousRawWorld = FVector::ZeroVector;
    FVector PreviousFilteredWorld = FVector::ZeroVector;
    FVector PreviousBodyInputWorld = FVector::ZeroVector;
    FVector PreviousRawUp = FVector::UpVector;

    bool bIsWaveEnabled = false;
    double WaveLength = 1.0;
    double FadeDistance = 1.0;
    FVector HeadInputWS = FVector::ZeroVector;
    FVector PoseUpWS = FVector::UpVector;
    double WaveDistance = 0.0;
    bool bIsPreviousRawJointValid = false;
    FVector PreviousProjectedPosition = FVector::ZeroVector;
    double ConnectorLength = 0.0;

    FExternalSolveContext(const FKMAnimNode_SpineFollow& node, const FTransform& componentTransform, float deltaTime, int32 frontIndex, int32 rearIndex)
        : Node(node), ComponentTransform(componentTransform), DeltaTime(deltaTime), FrontIndex(frontIndex), RearIndex(rearIndex),
          Cursor(node, node.ExternalHistory, node.ExternalHeadDirection)
    {
    }

    double PathDistance(const FVector& a, const FVector& b) const
    {
        const FVector delta = a - b;
        return Node.bIsExternalSurfacePath ? FVector::VectorPlaneProject(delta, PoseUpWS).Size()
            : FVector(delta.X, delta.Y, 0.0).Size();
    }

    void AdvanceCursor(double distance)
    {
        Cursor.Advance(distance);
        WaveDistance += distance;
    }
};

bool FKMAnimNode_SpineFollow::PrepareExternalChains(FComponentSpacePoseContext& output,
    const FTransform& componentTransform, int32& frontIndex, int32& rearIndex)
{
    if (!bIsSelfOverlapEnabled || ExternalHistory.IsEmpty())
    {
        ResetSelfOverlap();
    }

    if (ExternalHistory.IsEmpty())
    {
        bIsHeadPositionValid = false;
        for (FKMSpineFollowChainRuntime& runtime : RuntimeChains)
        {
            runtime.ResetPath();
        }
        return false;
    }

    frontIndex = INDEX_NONE;
    rearIndex = INDEX_NONE;
    for (int32 chainIndex = 0; chainIndex < Chains.Num(); ++chainIndex)
    {
        const FKMSpineFollowChain& chain = Chains[chainIndex];
        FKMSpineFollowChainRuntime& runtime = RuntimeChains[chainIndex];
        if (runtime.BoneIndices.Num() < 2)
        {
            runtime.ExternalLinks.Reset();
            continue;
        }
        int32& selectedIndex = chain.FollowAhead ? frontIndex : rearIndex;
        if (selectedIndex != INDEX_NONE)
        {
            ResetSelfOverlap();
            bIsHeadPositionValid = false;
            return false;
        }
        selectedIndex = chainIndex;
        runtime.InputTransforms.Reset();
        runtime.InputWorldPositions.Reset();
        runtime.InputLinkLengths.Reset();
        for (const FCompactPoseBoneIndex boneIndex : runtime.BoneIndices)
        {
            const FTransform input = output.Pose.GetComponentSpaceTransform(boneIndex);
            const FVector worldPosition = componentTransform.TransformPosition(input.GetTranslation());
            runtime.InputTransforms.Add(input);
            runtime.InputLinkLengths.Add(runtime.InputWorldPositions.IsEmpty() ? 0.0 : FVector::Dist(worldPosition, runtime.InputWorldPositions.Last()));
            runtime.InputWorldPositions.Add(worldPosition);
        }
    }

    if (frontIndex == INDEX_NONE && rearIndex == INDEX_NONE)
    {
        ResetSelfOverlap();
        bIsHeadPositionValid = false;
        return false;
    }
    return true;
}

void FKMAnimNode_SpineFollow::PrepareExternalSolveContext(FExternalSolveContext& context)
{
    const FVector headPosition = ExternalHistory.Last().Position;
    context.bIsLinkResetRequired = ResetPath || !bIsHeadPositionValid
        || FVector::DistSquared(headPosition, PreviousExternalHeadPosition)
            > FMath::Square(KMSpineFollowConstants::TeleportDistance);
    if (context.bIsLinkResetRequired)
    {
        ResetSelfOverlap();
    }
    const double headTravel = !context.bIsLinkResetRequired ? FVector::Dist(headPosition, PreviousExternalHeadPosition) : 0.0;
    PreviousExternalHeadPosition = headPosition;
    bIsHeadPositionValid = true;

    context.BodySpringStep = KMSpineFollowConstants::CriticalResponse95
        * FMath::Max(0.0, static_cast<double>(context.DeltaTime)) / KMSpineFollowConstants::BodyBlendTime;
    context.BodySpringDecay = FMath::Exp(-context.BodySpringStep);

    double totalLinkLength = 0.0;
    int32 linkCount = 0;
    for (int32 chainIndex = 0; chainIndex < Chains.Num(); ++chainIndex)
    {
        if (chainIndex != context.FrontIndex && chainIndex != context.RearIndex)
        {
            continue;
        }
        const auto& lengths = RuntimeChains[chainIndex].InputLinkLengths;
        for (int32 index = 1; index < lengths.Num(); ++index)
        {
            totalLinkLength += lengths[index];
            ++linkCount;
        }
    }
    context.CorrectionStep = totalLinkLength / FMath::Max(1, linkCount)
        * FMath::Max(0.0, static_cast<double>(context.DeltaTime)) / KMSpineFollowConstants::BodyBlendTime;
    context.MaxBodyStep = headTravel + context.CorrectionStep;

    context.bIsWaveEnabled = EnableExternalWave && ExternalWaveAmplitude > UE_SMALL_NUMBER;
    context.WaveLength = FMath::Max(1.0, static_cast<double>(ExternalWaveLength));
    context.FadeDistance = FMath::Max(1.0, static_cast<double>(ExternalWaveHeadFadeDistance));
    context.HeadInputWS = context.FrontIndex != INDEX_NONE ? RuntimeChains[context.FrontIndex].InputWorldPositions.Last()
        : RuntimeChains[context.RearIndex].InputWorldPositions[0];

    if (context.FrontIndex != INDEX_NONE && context.RearIndex != INDEX_NONE)
    {
        context.ConnectorLength = FVector::Dist(RuntimeChains[context.FrontIndex].InputWorldPositions[0],
            RuntimeChains[context.RearIndex].InputWorldPositions[0]);
    }

    const int32 headChainIndex = context.FrontIndex != INDEX_NONE ? context.FrontIndex : context.RearIndex;
    FVector poseUpCS;
    NormalizeUp(Chains[headChainIndex].ReferenceUp, FVector::UpVector, poseUpCS);
    context.PoseUpWS = context.ComponentTransform.TransformVectorNoScale(poseUpCS).GetSafeNormal(UE_SMALL_NUMBER, FVector::UpVector);
}

void FKMAnimNode_SpineFollow::EvaluateExternalChain(FExternalSolveContext& context, int32 chainIndex, bool bReverse, TArray<FBoneTransform>& outBoneTransforms)
{
    const FKMSpineFollowChainRuntime& runtime = RuntimeChains[chainIndex];
    FExternalChainWork& work = ChainWork;
    work.ChainIndex = chainIndex;
    work.bIsReverse = bReverse;
    work.Count = runtime.BoneIndices.Num();
    work.bIsSurfaceRotation = bIsExternalSurfacePath;

    work.VisualHeadIndex = bReverse ? work.Count - 1 : (context.FrontIndex == INDEX_NONE && chainIndex == context.RearIndex ? 0 : INDEX_NONE);
    work.Positions.SetNumUninitialized(work.Count, EAllowShrinking::No);
    work.Normals.SetNumUninitialized(work.Count, EAllowShrinking::No);
    if (bIsSelfOverlapEnabled)
    {
        work.OverlapNormals.SetNumUninitialized(work.Count, EAllowShrinking::No);
    }

    SampleExternalChainPath(context, work);
    FilterExternalChainPositions(context, work);
    WriteExternalChainPose(context, work, outBoneTransforms);
}

void FKMAnimNode_SpineFollow::SampleExternalChainPath(FExternalSolveContext& context, FExternalChainWork& work)
{
    FKMSpineFollowChainRuntime& runtime = RuntimeChains[work.ChainIndex];
    const FTransform& componentTransform = context.ComponentTransform;

    for (int32 step = 0; step < work.Count; ++step)
    {
        const int32 index = work.bIsReverse ? work.Count - 1 - step : step;
        if (step > 0)
        {
            const int32 previous = work.bIsReverse ? index + 1 : index - 1;
            context.AdvanceCursor(context.PathDistance(runtime.InputWorldPositions[index], runtime.InputWorldPositions[previous]));
        }
        FVector targetWorld = context.Cursor.Position;
        const FVector inputWorld = runtime.InputWorldPositions[index];
        if (bIsExternalSurfacePath)
        {
            const double anatomicalHeight = FVector::DotProduct(inputWorld - context.HeadInputWS, context.PoseUpWS);
            targetWorld += context.Cursor.Normal * anatomicalHeight;
        }
        else
        {
            targetWorld.Z += inputWorld.Z - context.HeadInputWS.Z;
        }
        work.Positions[index] = componentTransform.InverseTransformPosition(targetWorld);

        if (context.bIsWaveEnabled)
        {
            const FVector waveUp = bIsExternalSurfacePath ? context.Cursor.Normal : FVector::UpVector;
            const FVector forward = FVector::VectorPlaneProject(-context.Cursor.Backward, waveUp).GetSafeNormal();
            const FVector lateral = FVector::CrossProduct(waveUp, forward).GetSafeNormal();
            const double fade = FMath::Clamp(context.WaveDistance / context.FadeDistance, 0.0, 1.0);
            const double envelope = SmoothStep01(fade);
            const double phase = ExternalWavePhase - 2.0 * PI * context.WaveDistance / context.WaveLength;
            const double displacement = static_cast<double>(ExternalWaveAmplitude) * envelope * FMath::Sin(phase);
            const FVector offsetCS = componentTransform.InverseTransformVector(lateral * displacement);
            work.Positions[index] += offsetCS;
        }

        if (context.bIsPreviousRawJointValid)
        {
            const FVector previousWorld = componentTransform.TransformPosition(context.PreviousProjectedPosition);
            const FVector projectedWorld = componentTransform.TransformPosition(work.Positions[index]);
            FVector direction = (projectedWorld - previousWorld).GetSafeNormal();
            if (direction.IsNearlyZero())
            {
                direction = context.Cursor.Backward.GetSafeNormal();
            }
            if (direction.IsNearlyZero())
            {
                direction = -FVector::ForwardVector;
            }
            const double length = step == 0 ? context.ConnectorLength : runtime.InputLinkLengths[work.bIsReverse ? index + 1 : index];
            work.Positions[index] = componentTransform.InverseTransformPosition(previousWorld + direction * length);
        }
        context.PreviousProjectedPosition = work.Positions[index];
        context.bIsPreviousRawJointValid = true;
        if (bIsSelfOverlapEnabled)
        {
            work.OverlapNormals[index] = context.Cursor.Normal.GetSafeNormal(UE_SMALL_NUMBER, FVector::UpVector);
        }
        FVector worldUp = context.Cursor.Normal;
        if (work.bIsSurfaceRotation && index != work.VisualHeadIndex)
        {
            worldUp = GetBlendedExternalSurfaceNormal(context.Cursor.ArcDistanceFromHead, context.Cursor.Normal);
        }
        work.Normals[index] = componentTransform.InverseTransformVectorNoScale(worldUp).GetSafeNormal();
    }
}

void FKMAnimNode_SpineFollow::FilterExternalChainPositions(FExternalSolveContext& context, FExternalChainWork& work)
{
    FKMSpineFollowChainRuntime& runtime = RuntimeChains[work.ChainIndex];
    const FTransform& componentTransform = context.ComponentTransform;

    if (context.bIsLinkResetRequired || runtime.ExternalLinks.Num() != work.Count)
    {
        runtime.ExternalLinks.Reset(work.Count);
        runtime.ExternalLinks.SetNum(work.Count);
    }

    for (int32 step = 0; step < work.Count; ++step)
    {
        const int32 index = work.bIsReverse ? work.Count - 1 - step : step;
        const FVector rawWorld = componentTransform.TransformPosition(work.Positions[index]);
        const FVector inputWorld = runtime.InputWorldPositions[index];
        const FVector rawUp = componentTransform.TransformVectorNoScale(work.Normals[index]).GetSafeNormal(UE_SMALL_NUMBER, FVector::UpVector);
        FKMSpineFollowLinkRuntime& link = runtime.ExternalLinks[index];
        const FVector previousWorld = link.PreviousWorldPosition;
        const bool bHasPreviousPosition = link.bIsPositionValid;
        FVector filteredWorld = rawWorld;

        if (context.bIsPreviousBodyJointValid)
        {
            const double length = step == 0 ? context.ConnectorLength : runtime.InputLinkLengths[work.bIsReverse ? index + 1 : index];
            if (length > UE_SMALL_NUMBER)
            {
                const FVector fallback = link.bIsValid ? link.WorldFrame.GetAxisX() : (inputWorld - context.PreviousBodyInputWorld) / length;
                FVector direction = (rawWorld - context.PreviousRawWorld).GetSafeNormal(UE_SMALL_NUMBER, fallback);
                const int32 frameIndex = work.bIsReverse ? index : (step > 0 ? index - 1 : INDEX_NONE);
                const FVector frameUp = work.bIsReverse || frameIndex == INDEX_NONE ? rawUp : context.PreviousRawUp;
                const bool bSurface = bIsExternalSurfacePath
                    && (bIsExternalSurfaceHeadActive || IsNonFloorNormal(rawUp)
                        || IsNonFloorNormal(context.PreviousRawUp));
                const bool bApplyFrame = bSurface || link.bIsPreviousSurface || link.bIsBlending;
                const FQuat frame = BlendExternalLinkFrame(link, direction, frameUp, work.bIsReverse ? context.PreviousRawUp : rawUp, bSurface,
                    context.BodySpringDecay, context.BodySpringStep);
                direction = frame.GetAxisX();

                if (bApplyFrame && frameIndex != INDEX_NONE && frameIndex != work.VisualHeadIndex)
                {
                    work.Normals[frameIndex] = componentTransform.InverseTransformVectorNoScale(frame.GetAxisZ()).GetSafeNormal();
                }

                filteredWorld = context.PreviousFilteredWorld + direction * length;
                if (bHasPreviousPosition)
                {
                    filteredWorld = LimitExternalJointPosition(context.PreviousFilteredWorld, direction, previousWorld, rawUp, length, context.MaxBodyStep);
                }
            }
            else
            {
                filteredWorld = context.PreviousFilteredWorld;
                link = FKMSpineFollowLinkRuntime();
            }
        }
        else
        {
            link = FKMSpineFollowLinkRuntime();
            if (bHasPreviousPosition)
            {
                context.MaxBodyStep = FMath::Max(context.MaxBodyStep, FVector::Dist(filteredWorld, previousWorld) + context.CorrectionStep);
            }
        }

        link.PreviousWorldPosition = filteredWorld;
        link.bIsPositionValid = true;
        work.Positions[index] = componentTransform.InverseTransformPosition(filteredWorld);
        context.PreviousRawWorld = rawWorld;
        context.PreviousFilteredWorld = filteredWorld;
        context.PreviousBodyInputWorld = inputWorld;
        context.PreviousRawUp = rawUp;
        context.bIsPreviousBodyJointValid = true;
    }
}

void FKMAnimNode_SpineFollow::WriteExternalChainPose(FExternalSolveContext& context, FExternalChainWork& work, TArray<FBoneTransform>& outBoneTransforms)
{
    FKMSpineFollowChainRuntime& runtime = RuntimeChains[work.ChainIndex];
    const FTransform& componentTransform = context.ComponentTransform;

    const int32 overlapOutputStart = outBoneTransforms.Num();
    FQuat parentDelta = FQuat::Identity;
    FVector previousTarget = FVector::ZeroVector;
    FVector previousUp = FVector::ZeroVector;
    for (int32 index = 0; index < work.Count; ++index)
    {
        const FTransform& input = runtime.InputTransforms[index];
        FTransform result = input;
        FQuat rotation = input.GetRotation();

        if (index + 1 < work.Count)
        {
            const FVector source = (runtime.InputTransforms[index + 1].GetTranslation() - input.GetTranslation()).GetSafeNormal();
            const FVector target = (work.Positions[index + 1] - work.Positions[index]).GetSafeNormal();
            if (!source.IsNearlyZero() && !target.IsNearlyZero())
            {
                FVector sourceUp = FVector::VectorPlaneProject(rotation.RotateVector(runtime.LocalUpDirections[index]), source).GetSafeNormal();
                if (sourceUp.IsNearlyZero())
                {
                    sourceUp = Perpendicular(source);
                }
                FVector targetUp = FVector::VectorPlaneProject(work.Normals[index], target).GetSafeNormal();
                if (work.bIsSurfaceRotation)
                {
                    const FVector stableUp = previousTarget.IsNearlyZero() ? FVector::ZeroVector
                        : FQuat::FindBetweenNormals(previousTarget, target).RotateVector(previousUp);
                    targetUp = ResolveSurfaceRotationUp(target, work.Normals[index], stableUp, work.Normals[index + 1]);
                    previousTarget = target;
                    previousUp = targetUp;
                }
                else if (targetUp.IsNearlyZero())
                {
                    targetUp = Perpendicular(target);
                }
                rotation = RemapRotation(rotation, source, sourceUp, target, targetUp);
            }
            rotation.Normalize();
            parentDelta = rotation * input.GetRotation().Inverse();
        }
        else
        {
            rotation = (parentDelta * rotation).GetNormalized();
        }

        if (index == work.VisualHeadIndex)
        {
            const bool bHeadSurfaceRotation = work.bIsSurfaceRotation && bIsExternalSurfaceHeadActive;
            if (bHeadSurfaceRotation)
            {
                const int32 neighbor = work.bIsReverse ? index - 1 : index + 1;
                const FVector sourceUp = input.GetRotation().RotateVector(runtime.LocalUpDirections[index]).GetSafeNormal();
                const FVector sourceForward = FVector::VectorPlaneProject(
                    input.GetTranslation() - runtime.InputTransforms[neighbor].GetTranslation(), sourceUp).GetSafeNormal();
                const FVector targetUp = work.Normals[index].GetSafeNormal();
                FVector targetForward = FVector::VectorPlaneProject(
                    componentTransform.InverseTransformVectorNoScale(ExternalHeadDirection), targetUp).GetSafeNormal();
                if (targetForward.IsNearlyZero())
                {
                    targetForward = FVector::VectorPlaneProject(work.Positions[index] - work.Positions[neighbor], targetUp).GetSafeNormal();
                }

                if (!sourceForward.IsNearlyZero() && !sourceUp.IsNearlyZero()
                    && !targetForward.IsNearlyZero() && !targetUp.IsNearlyZero())
                {
                    rotation = RemapRotation(input.GetRotation(), sourceForward, sourceUp, targetForward, targetUp).GetNormalized();
                }
            }

            const bool bLimitHeadRotation = bHeadSurfaceRotation || runtime.bIsPreviousHeadSurfaceActive || runtime.bIsHeadReturnPending;
            const FQuat desiredWorld = (componentTransform.GetRotation() * rotation).GetNormalized();
            const FQuat resultWorld = LimitExternalHeadRotation(runtime, desiredWorld,
                componentTransform.TransformPosition(work.Positions[index]), context.DeltaTime, bLimitHeadRotation);
            runtime.bIsPreviousHeadSurfaceActive = bHeadSurfaceRotation;
            runtime.bIsHeadReturnPending = !bHeadSurfaceRotation
                && bLimitHeadRotation && FMath::Abs(resultWorld | desiredWorld) < KMSpineFollowConstants::RotationConvergenceDot;
            if (bLimitHeadRotation)
            {
                rotation = (componentTransform.GetRotation().Inverse() * resultWorld).GetNormalized();
            }
        }

        result.SetTranslation(work.Positions[index]);
        result.SetRotation(rotation.GetNormalized());
        outBoneTransforms.Add(FBoneTransform(runtime.BoneIndices[index], result));
    }

    CaptureExternalOverlapJoints(work, overlapOutputStart);
}

void FKMAnimNode_SpineFollow::CaptureExternalOverlapJoints(const FExternalChainWork& work, int32 overlapOutputStart)
{
    if (bIsSelfOverlapEnabled)
    {
        const int32 jointStart = OverlapJoints.Num();
        for (int32 step = 0; step < work.Count; ++step)
        {
            const int32 index = work.bIsReverse ? work.Count - 1 - step : step;

            const int32 neighbor = index + 1 < work.Count ? index + 1 : index - 1;
            const int32 neighborStep = work.bIsReverse ? work.Count - 1 - neighbor : neighbor;
            FSelfOverlapJoint& joint = OverlapJoints.AddDefaulted_GetRef();
            joint.OutputIndex = overlapOutputStart + index;
            joint.RotationNeighbor = jointStart + neighborStep;

            joint.bIsNextSegmentValid = step + 1 < work.Count;
            joint.WorldNormal = work.OverlapNormals[index];
        }
    }
}

void FKMAnimNode_SpineFollow::EvaluateExternalChains(FComponentSpacePoseContext& output, const FTransform& componentTransform,
    float deltaTime, TArray<FBoneTransform>& outBoneTransforms)
{
    OverlapJoints.Reset();
    int32 frontIndex = INDEX_NONE;
    int32 rearIndex = INDEX_NONE;
    if (!PrepareExternalChains(output, componentTransform, frontIndex, rearIndex))
    {
        return;
    }

    FExternalSolveContext context(*this, componentTransform, deltaTime, frontIndex, rearIndex);
    PrepareExternalSolveContext(context);
    if (bIsSelfOverlapEnabled)
    {
        const int32 frontCount = frontIndex != INDEX_NONE ? RuntimeChains[frontIndex].BoneIndices.Num() : 0;
        const int32 rearCount = rearIndex != INDEX_NONE ? RuntimeChains[rearIndex].BoneIndices.Num() : 0;
        OverlapJoints.Reserve(frontCount + rearCount);
    }

    if (frontIndex != INDEX_NONE)
    {
        EvaluateExternalChain(context, frontIndex, true, outBoneTransforms);
    }
    if (rearIndex != INDEX_NONE)
    {
        if (frontIndex != INDEX_NONE)
        {
            context.AdvanceCursor(context.PathDistance(RuntimeChains[frontIndex].InputWorldPositions[0], RuntimeChains[rearIndex].InputWorldPositions[0]));
        }
        EvaluateExternalChain(context, rearIndex, false, outBoneTransforms);
    }

    ResolveSelfOverlap(componentTransform, deltaTime, OverlapJoints, outBoneTransforms);
}

void FKMAnimNode_SpineFollow::EvaluateSkeletalControl_AnyThread(FComponentSpacePoseContext& output, TArray<FBoneTransform>& outBoneTransforms)
{
    if (!output.AnimInstanceProxy || RuntimeChains.Num() != Chains.Num())
    {
        return;
    }

    const FTransform componentTransform = output.AnimInstanceProxy->GetComponentTransform();
    const float deltaTime = PendingDeltaTime;
    PendingDeltaTime = 0.0f;

    if (EnableExternalWave)
    {
        ExternalWavePhase = FMath::Fmod(ExternalWavePhase + 2.0 * PI * FMath::Max(0.0f, ExternalWaveFrequency) * deltaTime, 2.0 * PI);
    }

    EvaluateExternalChains(output, componentTransform, deltaTime, outBoneTransforms);
    outBoneTransforms.Sort(FCompareBoneTransformIndex());
}
