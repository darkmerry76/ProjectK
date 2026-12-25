#include "KMAnimNode_SpineFollow.h"

#include "Algo/Reverse.h"
#include "Animation/AnimInstanceProxy.h"
#include "Math/RotationMatrix.h"
#include "Animation/AnimInstance.h"
#include "Components/SkeletalMeshComponent.h"
#include "GameFramework/Actor.h"
#include "Component/KMSegmentMoverComponent.h"
#include "DrawDebugHelpers.h"
#include "CoreGlobals.h"
#include "Engine/World.h"
#include "HAL/PlatformTime.h"

bool FKMAnimNode_SpineFollow::IsForwardChain(const FKMSpineFollowChain& chain) const
{
    return chain.SolverMode == EKMSpineFollowSolverMode::ReversePathHistory ||
        chain.SolverMode == EKMSpineFollowSolverMode::TargetIK ||
        chain.SolverMode == EKMSpineFollowSolverMode::ForwardPrediction ||
        (chain.SolverMode == EKMSpineFollowSolverMode::Legacy && chain.FollowAhead);
}

void FKMAnimNode_SpineFollow::KMSpineFollowNormalizeUp(const FVector& normal, const FVector& fallback, FVector& outNormal) const
{
    outNormal = normal;

    if (outNormal.ContainsNaN() || !outNormal.Normalize())
    {
        outNormal = fallback;
    }
}

FVector FKMAnimNode_SpineFollow::Perpendicular(const FVector& direction) const
{
    const FVector axis = FMath::Abs(direction.Z) < 0.9 ? FVector::UpVector : FVector::ForwardVector;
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
    bHasExternalHeadPosition = false;
    PreviousExternalHeadPosition = FVector::ZeroVector;
    bIsExternalSurfacePath = false;
    bIsExternalSurfaceHeadActive = false;
    ExternalSurfaceDebugSamples.Reset();
    NextSurfaceDebugLogTime = 0.0;
    ResetCompactSurfaceHistory();
    SegmentTrace = FSegmentTraceFrame();
    PreviousSegmentTrace = FSegmentTraceFrame();
    bIsSegmentTraceEnabled = false;

    for (FKMSpineFollowChainRuntime& runtime : RuntimeChains)
    {
        runtime.ResetPath();
    }
}

void FKMAnimNode_SpineFollow::UpdateInternal(const FAnimationUpdateContext& context)
{
    FAnimNode_SkeletalControlBase::UpdateInternal(context);
    PendingDeltaTime = FMath::Min(0.25f, PendingDeltaTime + FMath::Max(0.0f, context.GetDeltaTime()));
}

bool FKMAnimNode_SpineFollow::BuildChain(
    FKMSpineFollowChain& chain,
    FKMSpineFollowChainRuntime& runtime,
    const FBoneContainer& requiredBones)
{
    chain.StartBone.Initialize(requiredBones);
    chain.EndBone.Initialize(requiredBones);
    chain.PathSourceBone.Initialize(requiredBones);

    if (!chain.StartBone.IsValidToEvaluate(requiredBones) ||
        !chain.EndBone.IsValidToEvaluate(requiredBones))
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

    const FBoneReference& source = !chain.PathSourceBone.BoneName.IsNone()
        ? chain.PathSourceBone : PathSourceBone;

    if (chain.SolverMode == EKMSpineFollowSolverMode::ExternalPathHistory || source.BoneName.IsNone())
    {
        runtime.SourceIndex = startIndex;
    }
    else if (source.IsValidToEvaluate(requiredBones))
    {
        runtime.SourceIndex = source.GetCompactPoseIndex(requiredBones);
    }
    else
    {
        return false;
    }

    // A controlled descendant cannot serve as a stable driving anchor.
    if (runtime.SourceIndex != startIndex && runtime.BoneIndices.Contains(runtime.SourceIndex))
    {
        return false;
    }

    // Cache each bone's dorsal axis from the reference pose, not the moving pose.
    FVector referenceUp;
    KMSpineFollowNormalizeUp(chain.ReferenceUp, FVector::UpVector, referenceUp);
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

    runtime.InputTransforms.Reserve(runtime.BoneIndices.Num());
    return true;
}

void FKMAnimNode_SpineFollow::InitializeBoneReferences(const FBoneContainer& requiredBones)
{
    PathSourceBone.Initialize(requiredBones);
    RuntimeChains.Reset();
    RuntimeChains.SetNum(Chains.Num());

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

        bool conflict = false;

        for (const FCompactPoseBoneIndex boneIndex : runtime.BoneIndices)
        {
            if (usedBones.Contains(boneIndex.GetInt()) || parentBones.Contains(boneIndex.GetInt()))
            {
                conflict = true;
                break;
            }
        }

        TArray<int32> ancestors;
        FCompactPoseBoneIndex parentIndex = requiredBones.GetParentBoneIndex(runtime.BoneIndices[0]);

        while (parentIndex.GetInt() != INDEX_NONE)
        {
            if (usedBones.Contains(parentIndex.GetInt()))
            {
                conflict = true;
                break;
            }

            ancestors.Add(parentIndex.GetInt());
            parentIndex = requiredBones.GetParentBoneIndex(parentIndex);
        }

        if (conflict)
        {
            // Independent chains only; no overlapping or nested controls.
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

bool FKMAnimNode_SpineFollow::IsValidToEvaluate(
    const USkeleton* skeleton,
    const FBoneContainer& requiredBones)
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

void FKMAnimNode_SpineFollow::InitializePath(
    const FKMSpineFollowChain& chain,
    FKMSpineFollowChainRuntime& runtime,
    const FTransform& componentTransform,
    const FVector& anchor,
    const FVector& normal) const
{
    runtime.ResetPath();

    const FVector start = componentTransform.TransformPosition(runtime.InputTransforms[0].GetTranslation());
    const FVector next = componentTransform.TransformPosition(runtime.InputTransforms[1].GetTranslation());
    const FVector direction = (next - start).GetSafeNormal();
    runtime.ForwardDirection = IsForwardChain(chain) ? direction : -direction;
    runtime.MeasuredForward = runtime.ForwardDirection;
    runtime.IKBaseDirection = runtime.ForwardDirection;
    runtime.ForwardSampleAnchor = anchor;

    if (runtime.SourceIndex == runtime.BoneIndices[0] && !IsForwardChain(chain) &&
        FMath::IsNearlyZero(chain.PathOffset))
    {
        // Seed the past path with the incoming pose, oldest to newest.
        const int32 limit = FMath::Clamp(MaxHistoryPoints, 32, 8192);
        const int32 lastIndex = FMath::Min(runtime.InputTransforms.Num(), limit) - 1;

        for (int32 index = lastIndex; index >= 0; --index)
        {
            runtime.History.Add({componentTransform.TransformPosition(runtime.InputTransforms[index].GetTranslation()), normal, runtime.ForwardDirection});
        }
    }
    else
    {
        // Separate anchors and predicted paths have no measured history yet.
        double length = FMath::Abs(static_cast<double>(chain.PathOffset));

        for (int32 index = 1; index < runtime.InputTransforms.Num(); ++index)
        {
            length += FVector::Dist(
                componentTransform.TransformPosition(runtime.InputTransforms[index - 1].GetTranslation()),
                componentTransform.TransformPosition(runtime.InputTransforms[index].GetTranslation()));
        }

        runtime.History.Add({anchor - runtime.ForwardDirection * length, normal, runtime.ForwardDirection});
        runtime.History.Add({anchor, normal, runtime.ForwardDirection});
    }

    runtime.PreviousAnchor = anchor;
    runtime.AnchorNormal = normal;
    runtime.PathInitialized = true;
}

void FKMAnimNode_SpineFollow::RecordPath(
    FKMSpineFollowChainRuntime& runtime,
    const FVector& anchor,
    const FVector& normal) const
{
    const FVector movement = anchor - runtime.PreviousAnchor;

    if (!movement.IsNearlyZero())
    {
        runtime.HasMoved = true;
        runtime.ForwardDirection = movement.GetSafeNormal();
    }

    const double spacing = FMath::Max(0.1f, SampleDistance);
    const int32 limit = FMath::Clamp(MaxHistoryPoints, 32, 8192);
    const FKMSpineFollowPathPoint startPoint = runtime.History.Last();
    const FVector start = startPoint.Position;
    const FVector delta = anchor - start;
    const double distance = delta.Size();

    if (distance >= spacing)
    {
        const FVector direction = delta / distance;
        const int32 count = static_cast<int32>(FMath::Min(
            static_cast<double>(limit), FMath::FloorToDouble(distance / spacing)));
        const int32 removeCount = FMath::Max(0, runtime.History.Num() + count - limit);

        if (removeCount > 0)
        {
            runtime.History.RemoveAt(0, removeCount, EAllowShrinking::No);
        }

        for (int32 index = 1; index <= count; ++index)
        {
            // Retain the latest samples even when the movement exceeds capacity.
            const double sample = FMath::FloorToDouble(distance / spacing) - count + index;
            const double alpha = FMath::Clamp(spacing * sample / distance, 0.0, 1.0);
            runtime.History.Add({
                start + direction * (spacing * sample),
                InterpolateNormal(startPoint.Normal, normal, direction, alpha),
                direction});
        }
    }

    runtime.PreviousAnchor = anchor;
    runtime.AnchorNormal = normal;
}

FKMSpineFollowPathPoint FKMAnimNode_SpineFollow::SamplePath(
    const FKMSpineFollowChainRuntime& runtime,
    const FVector& anchor,
    double distance) const
{
    if (distance <= 0.0)
    {
        return {anchor - runtime.ForwardDirection * distance, runtime.AnchorNormal, runtime.ForwardDirection};
    }

    FKMSpineFollowPathPoint previous{anchor, runtime.AnchorNormal, runtime.ForwardDirection};
    FVector lastDirection = -runtime.ForwardDirection;

    for (int32 index = runtime.History.Num() - 1; index >= 0; --index)
    {
        const FKMSpineFollowPathPoint& point = runtime.History[index];
        const FVector delta = point.Position - previous.Position;
        const double length = delta.Size();

        if (length <= UE_SMALL_NUMBER)
        {
            continue;
        }

        lastDirection = delta / length;

        if (distance <= length)
        {
            return {previous.Position + lastDirection * distance,
                InterpolateNormal(previous.Normal, point.Normal, -lastDirection, distance / length),
                -lastDirection};
        }

        distance -= length;
        previous = point;
    }

    // Extrapolate beyond the oldest retained sample.
    return {previous.Position + lastDirection * distance, previous.Normal, -lastDirection};
}

void FKMAnimNode_SpineFollow::EvaluateTargetIK(
    const FKMSpineFollowChain& chain,
    FKMSpineFollowChainRuntime& runtime,
    const FTransform& componentTransform,
    float deltaTime,
    float weight,
    TArray<FBoneTransform>& outBoneTransforms) const
{
    const int32 boneCount = runtime.InputTransforms.Num();
    const int32 segmentCount = boneCount - 1;
    if (segmentCount < 1)
    {
        return;
    }

    const bool surfaceAligned = chain.RotationMode != EKMSpineFollowRotationMode::Free3D;
    FVector worldUp = runtime.AnchorNormal;
    if (chain.RotationMode == EKMSpineFollowRotationMode::FixedUp)
    {
        KMSpineFollowNormalizeUp(FixedUp, FVector::UpVector, worldUp);
    }
    const FVector up = componentTransform.InverseTransformVectorNoScale(worldUp).GetSafeNormal();
    const FVector root = runtime.InputTransforms[0].GetTranslation();
    FVector headWorld = runtime.ForwardDirection.GetSafeNormal();
    if (UseHeadTarget && !HeadTargetDirection.ContainsNaN() && !HeadTargetDirection.IsNearlyZero())
    {
        headWorld = HeadTargetDirection.GetSafeNormal();
    }
    if (surfaceAligned)
    {
        headWorld = FVector::VectorPlaneProject(headWorld, worldUp).GetSafeNormal();
    }
    if (headWorld.IsNearlyZero())
    {
        return;
    }

    // The base follows the head more slowly, rather than rotating the entire chain at once.
    FVector baseWorld = runtime.IKBaseDirection.GetSafeNormal();
    if (surfaceAligned)
    {
        baseWorld = FVector::VectorPlaneProject(baseWorld, worldUp).GetSafeNormal();
    }
    if (baseWorld.IsNearlyZero())
    {
        baseWorld = headWorld;
    }
    const double dot = FMath::Clamp(FVector::DotProduct(baseWorld, headWorld), -1.0, 1.0);
    FVector axis = FVector::CrossProduct(baseWorld, headWorld).GetSafeNormal();
    if (axis.IsNearlyZero() && dot < 0.0)
    {
        axis = surfaceAligned ? worldUp : Perpendicular(baseWorld);
    }
    const double angle = FMath::Acos(dot);
    const double blend = chain.BaseFollowSpeed > 0.0f
        ? 1.0 - FMath::Exp(-static_cast<double>(chain.BaseFollowSpeed) * deltaTime) : 1.0;
    if (!axis.IsNearlyZero())
    {
        baseWorld = FQuat(axis, angle * blend).RotateVector(baseWorld).GetSafeNormal();
    }
    runtime.IKBaseDirection = baseWorld;

    // Seed a curved chain in component space with progressively changing headings.
    // This also supplies a reachable automatic head target without Blueprint input.
    runtime.IKPositions.SetNumUninitialized(boneCount);
    runtime.IKLengths.SetNumUninitialized(segmentCount);
    runtime.IKPositions[0] = root;
    double totalLength = 0.0;
    const FVector baseDirection = componentTransform.InverseTransformVectorNoScale(baseWorld).GetSafeNormal();
    const FVector headDirection = componentTransform.InverseTransformVectorNoScale(headWorld).GetSafeNormal();
    const double bendAngle = FMath::Acos(FMath::Clamp(FVector::DotProduct(baseDirection, headDirection), -1.0, 1.0));
    FVector bendAxis = FVector::CrossProduct(baseDirection, headDirection).GetSafeNormal();
    if (bendAxis.IsNearlyZero() && bendAngle > PI * 0.5)
    {
        bendAxis = surfaceAligned ? up : Perpendicular(baseDirection);
    }
    for (int32 index = 0; index < segmentCount; ++index)
    {
        const double length = FVector::Dist(runtime.InputTransforms[index].GetTranslation(),
            runtime.InputTransforms[index + 1].GetTranslation());
        runtime.IKLengths[index] = length;
        totalLength += length;
        const double alpha = segmentCount > 1 ? static_cast<double>(index) / (segmentCount - 1) : 1.0;
        const FVector direction = bendAxis.IsNearlyZero() ? headDirection
            : FQuat(bendAxis, bendAngle * alpha).RotateVector(baseDirection).GetSafeNormal();
        runtime.IKPositions[index + 1] = runtime.IKPositions[index] + direction * length;
    }
    if (totalLength <= UE_SMALL_NUMBER)
    {
        return;
    }

    FVector target = runtime.IKPositions.Last();
    if (UseHeadTarget && !HeadTargetLocation.ContainsNaN())
    {
        target = componentTransform.InverseTransformPosition(HeadTargetLocation);
    }

    // FABRIK: unreachable targets extend the chain; reachable targets preserve each link.
    const FVector rootToTarget = target - root;
    if (rootToTarget.Size() >= totalLength)
    {
        const FVector direction = rootToTarget.GetSafeNormal();
        for (int32 index = 0; index < segmentCount; ++index)
        {
            runtime.IKPositions[index + 1] = runtime.IKPositions[index] + direction * runtime.IKLengths[index];
        }
    }
    else
    {
        const double tolerance = FMath::Max(0.01f, chain.IKTolerance);
        for (int32 iteration = 0; iteration < FMath::Clamp(chain.IKIterations, 1, 32); ++iteration)
        {
            if (FVector::DistSquared(runtime.IKPositions.Last(), target) <= tolerance * tolerance)
            {
                break;
            }
            runtime.IKPositions.Last() = target;
            for (int32 index = segmentCount - 1; index >= 0; --index)
            {
                FVector direction = (runtime.IKPositions[index] - runtime.IKPositions[index + 1]).GetSafeNormal();
                if (direction.IsNearlyZero())
                {
                    direction = -headDirection;
                }
                runtime.IKPositions[index] = runtime.IKPositions[index + 1] + direction * runtime.IKLengths[index];
            }
            runtime.IKPositions[0] = root;
            for (int32 index = 0; index < segmentCount; ++index)
            {
                FVector direction = (runtime.IKPositions[index + 1] - runtime.IKPositions[index]).GetSafeNormal();
                if (direction.IsNearlyZero())
                {
                    direction = headDirection;
                }
                runtime.IKPositions[index + 1] = runtime.IKPositions[index] + direction * runtime.IKLengths[index];
            }
        }
    }

    // Reconstruct by FK so the original local translations and scales are preserved.
    FTransform currentTransform = runtime.InputTransforms[0];
    for (int32 index = 0; index < boneCount; ++index)
    {
        const bool last = index == segmentCount;
        const FTransform childLocal = last ? FTransform::Identity
            : runtime.InputTransforms[index + 1].GetRelativeTransform(runtime.InputTransforms[index]);
        const FQuat currentRotation = currentTransform.GetRotation();
        FVector currentDirection;
        FVector targetDirection;
        if (last)
        {
            const FVector inputDirection = (runtime.InputTransforms[index].GetTranslation() -
                runtime.InputTransforms[index - 1].GetTranslation()).GetSafeNormal();
            const FVector localForward = runtime.InputTransforms[index].GetRotation().UnrotateVector(inputDirection);
            currentDirection = currentRotation.RotateVector(localForward).GetSafeNormal();
            targetDirection = headDirection;
        }
        else
        {
            currentDirection = currentTransform.TransformVector(childLocal.GetTranslation()).GetSafeNormal();
            targetDirection = (runtime.IKPositions[index + 1] - runtime.IKPositions[index]).GetSafeNormal();
        }
        if (!currentDirection.IsNearlyZero() && !targetDirection.IsNearlyZero())
        {
            FQuat targetRotation;
            if (!surfaceAligned)
            {
                targetRotation = FQuat::FindBetweenNormals(currentDirection, targetDirection) * currentRotation;
            }
            else
            {
                FVector sourceUp = FVector::VectorPlaneProject(currentRotation.RotateVector(runtime.LocalUpDirections[index]),
                    currentDirection).GetSafeNormal();
                if (sourceUp.IsNearlyZero())
                {
                    sourceUp = Perpendicular(currentDirection);
                }
                FVector targetUp = FVector::VectorPlaneProject(up, targetDirection).GetSafeNormal();
                if (targetUp.IsNearlyZero())
                {
                    targetUp = FVector::VectorPlaneProject(sourceUp, targetDirection).GetSafeNormal();
                    if (targetUp.IsNearlyZero())
                    {
                        targetUp = Perpendicular(targetDirection);
                    }
                }
                const FQuat sourceFrame(FRotationMatrix::MakeFromXZ(currentDirection, sourceUp));
                const FQuat targetFrame(FRotationMatrix::MakeFromXZ(targetDirection, targetUp));
                targetRotation = targetFrame * sourceFrame.Inverse() * currentRotation;
            }
            currentTransform.SetRotation(FQuat::Slerp(currentRotation, targetRotation.GetNormalized(), weight).GetNormalized());
        }
        outBoneTransforms.Add(FBoneTransform(runtime.BoneIndices[index], currentTransform));
        if (!last)
        {
            currentTransform = childLocal * currentTransform;
        }
    }
}


void FKMAnimNode_SpineFollow::EvaluateReversePathHistory(
    const FKMSpineFollowChain& chain,
    FKMSpineFollowChainRuntime& runtime,
    const FTransform& componentTransform,
    float deltaTime,
    float weight,
    TArray<FBoneTransform>& outBoneTransforms) const
{
    const int32 count = runtime.InputTransforms.Num();
    if (count < 2)
    {
        return;
    }

    const FVector base = componentTransform.TransformPosition(runtime.InputTransforms[0].GetTranslation());
    const FVector motionOrigin = componentTransform.GetTranslation();
    FVector normal = runtime.AnchorNormal;
    if (chain.RotationMode == EKMSpineFollowRotationMode::FixedUp)
    {
        KMSpineFollowNormalizeUp(FixedUp, FVector::UpVector, normal);
    }
    const bool surfaceAligned = chain.RotationMode != EKMSpineFollowRotationMode::Free3D;
    FVector heading = runtime.ForwardDirection.GetSafeNormal();
    if (UseHeadTarget && !HeadTargetDirection.ContainsNaN() && !HeadTargetDirection.IsNearlyZero())
    {
        heading = HeadTargetDirection.GetSafeNormal();
    }
    if (surfaceAligned)
    {
        heading = FVector::VectorPlaneProject(heading, normal).GetSafeNormal();
    }
    if (heading.IsNearlyZero())
    {
        heading = runtime.HeadHistory.IsEmpty() ? FVector::ZeroVector : runtime.HeadHistory.Last().Tangent.GetSafeNormal();
    }
    if (heading.IsNearlyZero())
    {
        return;
    }

    runtime.IKPositions.SetNumUninitialized(count);
    runtime.IKLengths.SetNumUninitialized(count - 1);
    runtime.HeadSampleNormals.SetNumUninitialized(count);
    double totalLength = 0.0;
    for (int32 index = 0; index < count - 1; ++index)
    {
        const double length = FVector::Dist(
            componentTransform.TransformPosition(runtime.InputTransforms[index].GetTranslation()),
            componentTransform.TransformPosition(runtime.InputTransforms[index + 1].GetTranslation()));
        runtime.IKLengths[index] = length;
        totalLength += length;
    }
    if (totalLength <= UE_SMALL_NUMBER)
    {
        return;
    }

    if (!runtime.HeadHistoryInitialized || runtime.HeadHistory.IsEmpty())
    {
        runtime.HeadHistory.Reset();
        for (const FTransform& transform : runtime.InputTransforms)
        {
            runtime.HeadHistory.Add({componentTransform.TransformPosition(transform.GetTranslation()), normal, heading});
        }
        runtime.VirtualHead = runtime.HeadHistory.Last().Position;
        runtime.PreviousMotionOrigin = motionOrigin;
        runtime.HeadHistoryInitialized = true;
    }

    // World trajectory is independent of the rotating start bone. Only actual
    // component-origin translation advances the automatic head.
    const FVector motionDelta = motionOrigin - runtime.PreviousMotionOrigin;
    const double travel = motionDelta.Size();
    FVector target = runtime.VirtualHead;
    if (UseHeadTarget && !HeadTargetLocation.ContainsNaN())
    {
        target = HeadTargetLocation;
    }
    else if (travel > UE_SMALL_NUMBER)
    {
        target += heading * travel;

        // Correct long-term drift only while translating. Do not pull the
        // virtual head toward a newly rotated base-relative heading.
        const FVector toOrigin = motionOrigin - target;
        const double maxDrift = totalLength + FVector::Dist(base, motionOrigin);
        const double excess = FMath::Max(0.0, toOrigin.Size() - maxDrift);
        if (excess > UE_SMALL_NUMBER)
        {
            target += toOrigin.GetSafeNormal() * FMath::Min(excess, travel);
        }
    }
    runtime.PreviousMotionOrigin = motionOrigin;
    runtime.VirtualHead = target;

    // Store the virtual head trajectory, not the current FK or IK output.
    const int32 limit = FMath::Clamp(MaxHistoryPoints, 32, 8192);
    const double spacing = FMath::Max(0.1f, SampleDistance);
    const FKMSpineFollowPathPoint last = runtime.HeadHistory.Last();
    const FVector movement = target - last.Position;
    const double distance = movement.Size();
    if (distance >= spacing)
    {
        const FVector tangent = movement / distance;
        const double samples = FMath::FloorToDouble(distance / spacing);
        const int32 added = static_cast<int32>(FMath::Min(samples, static_cast<double>(limit)));
        const int32 removeCount = FMath::Max(0, runtime.HeadHistory.Num() + added - limit);
        if (removeCount > 0)
        {
            runtime.HeadHistory.RemoveAt(0, removeCount, EAllowShrinking::No);
        }
        for (int32 index = 1; index <= added; ++index)
        {
            const double along = spacing * (samples - added + index);
            runtime.HeadHistory.Add({last.Position + tangent * along,
                InterpolateNormal(last.Normal, normal, tangent, FMath::Clamp(along / distance, 0.0, 1.0)), tangent});
        }
    }

    // Reverse arc-length sampling: newest point is the head, oldest is towards the base.
    // The cursor only moves backwards, so sampling is O(history + bones).
    runtime.IKPositions.Last() = target;
    runtime.HeadSampleNormals.Last() = normal;
    FKMSpineFollowPathPoint cursor{target, normal, heading};
    FVector backward = -heading;
    int32 historyIndex = runtime.HeadHistory.Num() - 1;
    for (int32 index = count - 2; index >= 0; --index)
    {
        double remaining = runtime.IKLengths[index];
        while (remaining > UE_SMALL_NUMBER && historyIndex >= 0)
        {
            const FKMSpineFollowPathPoint& point = runtime.HeadHistory[historyIndex];
            const FVector delta = point.Position - cursor.Position;
            const double length = delta.Size();
            if (length <= UE_SMALL_NUMBER)
            {
                --historyIndex;
                continue;
            }
            backward = delta / length;
            if (remaining < length)
            {
                cursor.Normal = InterpolateNormal(cursor.Normal, point.Normal, -backward, remaining / length);
                cursor.Position += backward * remaining;
                remaining = 0.0;
            }
            else
            {
                remaining -= length;
                cursor = point;
                --historyIndex;
            }
        }
        cursor.Position += backward * remaining;
        runtime.IKPositions[index] = cursor.Position;
        runtime.HeadSampleNormals[index] = cursor.Normal;
    }

    // Keep the recorded world path intact. Reconcile the fixed base only in
    // the temporary solve buffer; never write the reachable target to history.
    const double reserve = FMath::Clamp(static_cast<double>(chain.ReverseReachReserve), 0.0, 0.2);
    const FVector rootToTarget = target - base;
    const double reach = totalLength * (1.0 - reserve);
    const FVector solveTarget = rootToTarget.Size() > reach
        ? base + rootToTarget.GetClampedToMaxSize(reach) : target;

    const int32 iterations = FMath::Clamp(chain.IKIterations, 1, 32);
    const double tolerance = FMath::Max(0.01f, chain.IKTolerance);
    for (int32 iteration = 0; iteration < iterations; ++iteration)
    {
        runtime.IKPositions.Last() = solveTarget;
        for (int32 index = count - 2; index >= 0; --index)
        {
            FVector direction = (runtime.IKPositions[index] - runtime.IKPositions[index + 1]).GetSafeNormal();
            if (direction.IsNearlyZero())
            {
                direction = -heading;
            }
            runtime.IKPositions[index] = runtime.IKPositions[index + 1] + direction * runtime.IKLengths[index];
        }
        runtime.IKPositions[0] = base;
        for (int32 index = 0; index < count - 1; ++index)
        {
            FVector direction = (runtime.IKPositions[index + 1] - runtime.IKPositions[index]).GetSafeNormal();
            if (direction.IsNearlyZero())
            {
                direction = heading;
            }
            runtime.IKPositions[index + 1] = runtime.IKPositions[index] + direction * runtime.IKLengths[index];
        }
        if (FVector::DistSquared(runtime.IKPositions.Last(), solveTarget) <= tolerance * tolerance)
        {
            break;
        }
    }

    // Convert the solved directions back into the real parent-to-child hierarchy.
    // FK retains the original local translations and scales.
    FTransform currentTransform = runtime.InputTransforms[0];
    const FVector headDirection = heading;
    for (int32 index = 0; index < count; ++index)
    {
        const bool lastBone = index == count - 1;
        const FTransform childLocal = lastBone ? FTransform::Identity
            : runtime.InputTransforms[index + 1].GetRelativeTransform(runtime.InputTransforms[index]);
        const FQuat currentRotation = currentTransform.GetRotation();
        FVector currentDirection;
        FVector targetDirection;
        if (lastBone)
        {
            const FVector inputDirection = (runtime.InputTransforms[index].GetTranslation() -
                runtime.InputTransforms[index - 1].GetTranslation()).GetSafeNormal();
            currentDirection = currentRotation.RotateVector(runtime.InputTransforms[index].GetRotation().UnrotateVector(inputDirection)).GetSafeNormal();
            targetDirection = componentTransform.InverseTransformVectorNoScale(headDirection).GetSafeNormal();
        }
        else
        {
            currentDirection = currentTransform.TransformVector(childLocal.GetTranslation()).GetSafeNormal();
            targetDirection = componentTransform.InverseTransformVectorNoScale(
                runtime.IKPositions[index + 1] - runtime.IKPositions[index]).GetSafeNormal();
        }
        if (!currentDirection.IsNearlyZero() && !targetDirection.IsNearlyZero())
        {
            FQuat targetRotation;
            if (!surfaceAligned)
            {
                targetRotation = FQuat::FindBetweenNormals(currentDirection, targetDirection) * currentRotation;
            }
            else
            {
                const FVector up = componentTransform.InverseTransformVectorNoScale(runtime.HeadSampleNormals[index]).GetSafeNormal();
                FVector sourceUp = FVector::VectorPlaneProject(currentRotation.RotateVector(runtime.LocalUpDirections[index]), currentDirection).GetSafeNormal();
                if (sourceUp.IsNearlyZero())
                {
                    sourceUp = Perpendicular(currentDirection);
                }
                FVector targetUp = FVector::VectorPlaneProject(up, targetDirection).GetSafeNormal();
                if (targetUp.IsNearlyZero())
                {
                    targetUp = FVector::VectorPlaneProject(sourceUp, targetDirection).GetSafeNormal();
                    if (targetUp.IsNearlyZero())
                    {
                        targetUp = Perpendicular(targetDirection);
                    }
                }
                const FQuat sourceFrame(FRotationMatrix::MakeFromXZ(currentDirection, sourceUp));
                const FQuat targetFrame(FRotationMatrix::MakeFromXZ(targetDirection, targetUp));
                targetRotation = targetFrame * sourceFrame.Inverse() * currentRotation;
            }
            currentTransform.SetRotation(FQuat::Slerp(currentRotation, targetRotation.GetNormalized(), weight).GetNormalized());
        }
        outBoneTransforms.Add(FBoneTransform(runtime.BoneIndices[index], currentTransform));
        if (!lastBone)
        {
            currentTransform = childLocal * currentTransform;
        }
    }
}

void FKMAnimNode_SpineFollow::EvaluateChain(
    const FKMSpineFollowChain& chain,
    FKMSpineFollowChainRuntime& runtime,
    FComponentSpacePoseContext& output,
    const FTransform& componentTransform,
    float deltaTime,
    TArray<FBoneTransform>& outBoneTransforms) const
{
    const int32 boneCount = runtime.BoneIndices.Num();

    if (boneCount < 2)
    {
        return;
    }

    runtime.InputTransforms.Reset();

    for (const FCompactPoseBoneIndex boneIndex : runtime.BoneIndices)
    {
        runtime.InputTransforms.Add(output.Pose.GetComponentSpaceTransform(boneIndex));
    }

    const bool reverseHistory = chain.SolverMode == EKMSpineFollowSolverMode::ReversePathHistory;
    // A rotating bone offset must not be interpreted as linear travel.
    const FVector anchor = reverseHistory ? componentTransform.GetTranslation()
        : componentTransform.TransformPosition(
            output.Pose.GetComponentSpaceTransform(runtime.SourceIndex).GetTranslation());

    FVector normal;
    KMSpineFollowNormalizeUp(SurfaceNormal, runtime.AnchorNormal, normal);

    if (!runtime.PathInitialized || ResetPath ||
        FVector::Dist(anchor, runtime.PreviousAnchor) > FMath::Max(1.0f, TeleportDistance))
    {
        InitializePath(chain, runtime, componentTransform, anchor, normal);
        if (chain.SolverMode == EKMSpineFollowSolverMode::ReversePathHistory)
        {
            runtime.PreviousMotionOrigin = componentTransform.GetTranslation();
            for (const FTransform& transform : runtime.InputTransforms)
            {
                runtime.HeadHistory.Add({componentTransform.TransformPosition(transform.GetTranslation()), normal, runtime.ForwardDirection});
            }
            runtime.VirtualHead = runtime.HeadHistory.Last().Position;
            runtime.HeadHistoryInitialized = true;
        }
        return;
    }

    const FVector previousForward = runtime.ForwardDirection;
    RecordPath(runtime, anchor, normal);

    if (IsForwardChain(chain))
    {
        // RecordPath updates the raw tangent; keep the filtered heading independent.
        const bool constrainToSurface = chain.RotationMode != EKMSpineFollowRotationMode::Free3D;
        FVector up = normal;
        if (chain.RotationMode == EKMSpineFollowRotationMode::FixedUp)
        {
            KMSpineFollowNormalizeUp(FixedUp, FVector::UpVector, up);
        }

        const FVector displacement = anchor - runtime.ForwardSampleAnchor;
        const FVector planarDisplacement = constrainToSurface
            ? FVector::VectorPlaneProject(displacement, up) : displacement;
        if (planarDisplacement.Size() >= FMath::Max(0.1f, chain.MinForwardSampleDistance))
        {
            runtime.MeasuredForward = planarDisplacement.GetSafeNormal();
            runtime.ForwardSampleAnchor = anchor;
        }

        FVector target = ForwardDirection.ContainsNaN()
            ? FVector::ZeroVector : ForwardDirection.GetSafeNormal();
        if (target.IsNearlyZero())
        {
            target = runtime.MeasuredForward;
        }
        else
        {
            runtime.HasMoved = true;
        }

        FVector current = previousForward.GetSafeNormal();
        if (constrainToSurface)
        {
            current = FVector::VectorPlaneProject(current, up).GetSafeNormal();
            target = FVector::VectorPlaneProject(target, up).GetSafeNormal();
        }
        if (current.IsNearlyZero())
        {
            current = target;
        }
        if (target.IsNearlyZero())
        {
            target = current;
        }

        runtime.ForwardDirection = current;
        if (!current.IsNearlyZero() && !target.IsNearlyZero() && deltaTime > 0.0f)
        {
            const double dot = FMath::Clamp(FVector::DotProduct(current, target), -1.0, 1.0);
            FVector axis = FVector::CrossProduct(current, target).GetSafeNormal();
            if (axis.IsNearlyZero() && dot < 0.0)
            {
                axis = constrainToSurface ? up : Perpendicular(current);
            }

            const double angle = FMath::Acos(dot);
            const double blendAlpha = chain.ForwardBlendSpeed > 0.0f
                ? 1.0 - FMath::Exp(-static_cast<double>(chain.ForwardBlendSpeed) * deltaTime) : 1.0;
            double step = angle * blendAlpha;
            if (chain.ForwardTurnSpeed > 0.0f)
            {
                step = FMath::Min(step, FMath::DegreesToRadians(
                    static_cast<double>(chain.ForwardTurnSpeed) * deltaTime));
            }

            if (!axis.IsNearlyZero())
            {
                runtime.ForwardDirection = FQuat(axis, step).RotateVector(current).GetSafeNormal();
            }
        }
    }

    const float weight = FMath::Clamp(chain.Weight, 0.0f, 1.0f);

    if ((!runtime.HasMoved && !reverseHistory &&
        !(chain.SolverMode == EKMSpineFollowSolverMode::TargetIK && UseHeadTarget)) || weight <= UE_SMALL_NUMBER)
    {
        return;
    }

    if (chain.SolverMode == EKMSpineFollowSolverMode::ReversePathHistory)
    {
        EvaluateReversePathHistory(chain, runtime, componentTransform, deltaTime, weight, outBoneTransforms);
        return;
    }

    if (chain.SolverMode == EKMSpineFollowSolverMode::TargetIK)
    {
        EvaluateTargetIK(chain, runtime, componentTransform, deltaTime, weight, outBoneTransforms);
        return;
    }

    FTransform currentTransform = runtime.InputTransforms[0];
    double distance = 0.0;

    for (int32 index = 0; index < boneCount - 1; ++index)
    {
        const FTransform childLocal = runtime.InputTransforms[index + 1].GetRelativeTransform(runtime.InputTransforms[index]);
        const double currentSampleDistance = chain.PathOffset + (IsForwardChain(chain) ? -distance : distance);
        const FKMSpineFollowPathPoint currentSample = SamplePath(runtime, anchor, currentSampleDistance);
        distance += FVector::Dist(
            componentTransform.TransformPosition(runtime.InputTransforms[index].GetTranslation()),
            componentTransform.TransformPosition(runtime.InputTransforms[index + 1].GetTranslation()));

        const double sampleDistance = chain.PathOffset + (IsForwardChain(chain) ? -distance : distance);
        const FVector targetPosition = componentTransform.InverseTransformPosition(SamplePath(runtime, anchor, sampleDistance).Position);
        const FVector currentDirection = currentTransform.TransformVector(childLocal.GetTranslation()).GetSafeNormal();
        FVector targetDirection = (targetPosition - currentTransform.GetTranslation()).GetSafeNormal();

        // Predicted samples use a direction, not an absolute position correction.
        // This prevents accumulated FK position error from producing pitch jitter.
        if (IsForwardChain(chain) && sampleDistance <= 0.0)
        {
            targetDirection = componentTransform.InverseTransformVectorNoScale(
                runtime.ForwardDirection).GetSafeNormal();
        }

        if (!currentDirection.IsNearlyZero() && !targetDirection.IsNearlyZero())
        {
            const FQuat currentRotation = currentTransform.GetRotation();
            FQuat targetRotation;

            if (chain.RotationMode == EKMSpineFollowRotationMode::Free3D)
            {
                targetRotation = FQuat::FindBetweenNormals(currentDirection, targetDirection) * currentRotation;
            }
            else
            {
                FVector worldUp = currentSample.Normal;
                if (chain.RotationMode == EKMSpineFollowRotationMode::FixedUp)
                {
                    KMSpineFollowNormalizeUp(FixedUp, FVector::UpVector, worldUp);
                }
                const FVector desiredUp = componentTransform.InverseTransformVectorNoScale(worldUp).GetSafeNormal();
                FVector sourceUp = FVector::VectorPlaneProject(
                    currentRotation.RotateVector(runtime.LocalUpDirections[index]), currentDirection).GetSafeNormal();
                if (sourceUp.IsNearlyZero())
                {
                    sourceUp = Perpendicular(currentDirection);
                }

                FVector targetUp = FVector::VectorPlaneProject(desiredUp, targetDirection).GetSafeNormal();
                if (targetUp.IsNearlyZero())
                {
                    // When normal and direction coincide, preserve the transported dorsal axis.
                    targetUp = FVector::VectorPlaneProject(sourceUp, targetDirection).GetSafeNormal();
                    if (targetUp.IsNearlyZero())
                    {
                        targetUp = Perpendicular(targetDirection);
                    }
                }

                const FQuat sourceFrame(FRotationMatrix::MakeFromXZ(currentDirection, sourceUp));
                const FQuat targetFrame(FRotationMatrix::MakeFromXZ(targetDirection, targetUp));
                targetRotation = targetFrame * sourceFrame.Inverse() * currentRotation;
            }

            currentTransform.SetRotation(FQuat::Slerp(currentRotation, targetRotation.GetNormalized(), weight).GetNormalized());
        }

        outBoneTransforms.Add(FBoneTransform(runtime.BoneIndices[index], currentTransform));
        currentTransform = childLocal * currentTransform;
    }

    outBoneTransforms.Add(FBoneTransform(runtime.BoneIndices.Last(), currentTransform));
}


bool FKMAnimNode_SpineFollow::HasPreUpdate() const
{
    return true;
}

bool FKMAnimNode_SpineFollow::IsSurfaceBoneDebugEnabled() const
{
#if !UE_BUILD_SHIPPING
    return DrawSampledSurfaceNormalDebug == true || DrawBlendedSurfaceNormalDebug == true
        || DrawTargetSurfaceNormalDebug == true || DrawAppliedSurfaceNormalDebug == true
        || DrawSurfaceForwardDebug == true || DrawFinalMeshSurfaceNormalDebug == true;
#else
    return false;
#endif
}

void FKMAnimNode_SpineFollow::ResetCompactSurfaceHistory()
{
    CompactSurfaceHistoryBones.Reset();
    LastHistoryCapsuleTransform = FTransform::Identity;
    LastHistoryHeadPosition = FVector::ZeroVector;
    LastHistoryHeadNormal = FVector::UpVector;
    LastHistoryHeadForward = FVector::ForwardVector;
    bHasHistoryCapsule = false;
    bWasHistorySurfaceActive = false;
    bWasHistoryMixedPath = false;
    bHasHistorySession = false;
    SurfaceHistoryMeshId = 0;
    LastSurfaceHistoryFilter = NAME_None;
    LastSurfaceHistoryStride = 1;
    SurfaceHistoryStartTime = 0.0;
    LastHistoryCapsuleTime = 0.0;
}

void FKMAnimNode_SpineFollow::FlushCompactSurfaceHistory(const USkeletalMeshComponent* mesh, const AActor* owner)
{
#if !UE_BUILD_SHIPPING
    if (LogSurfaceHistory == false)
    {
        if (bHasHistorySession == true)
        {
            ResetCompactSurfaceHistory();
        }
        return;
    }

    if (mesh == nullptr || ExternalSurfaceDebugSamples.IsEmpty())
    {
        return;
    }

    const uint32 meshId = mesh->GetUniqueID();
    const int32 stride = FMath::Max(1, SurfaceHistoryBoneStride);
    const double now = ExternalSurfaceDebugSnapshotTime;
    if (bHasHistorySession == false || SurfaceHistoryMeshId != meshId
        || LastSurfaceHistoryFilter != SurfaceHistoryBoneFilter || LastSurfaceHistoryStride != stride
        || now < SurfaceHistoryStartTime)
    {
        ResetCompactSurfaceHistory();
        bHasHistorySession = true;
        SurfaceHistoryMeshId = meshId;
        LastSurfaceHistoryFilter = SurfaceHistoryBoneFilter;
        LastSurfaceHistoryStride = stride;
        SurfaceHistoryStartTime = now;

        UE_LOG(LogTemp, Log, TEXT("[SH] V413|id=%u|owner=%s|pos=cm*10|dir=unit*1000|time=ms|weight=*1000|flags=head:1,targetFrame:2,output:4,meshPose:8,frameError:16|err=deg*10|MN/MF=previousMeshPose"),
            meshId, *GetNameSafe(owner));
        UE_LOG(LogTemp, Log, TEXT("[SH] C|id|frame|time|surface|mixed|capsuleP|capsuleN|capsuleF|headP|headN|headF"));
        UE_LOG(LogTemp, Log, TEXT("[SH] B|id|frame|bone|flags|arc|weight|pathP|boneP|PN|BN|TN|AN|FN|PF|TF|AF|MN|MF|EN|EF"));
        UE_LOG(LogTemp, Log, TEXT("[SH] X|id|snapshot|prepared|current|preP|preN|preF|evalP|evalN|evalF|nowP|nowN|nowF|preEvalDeg10|evalNowDeg10"));
    }

    const double interval = FMath::Max(0.0, static_cast<double>(SurfaceHistoryLogInterval));
    const double positionThreshold = FMath::Max(0.0, static_cast<double>(SurfaceHistoryPositionThreshold));
    const double positionThresholdSquared = FMath::Square(positionThreshold);
    const double angleThreshold = FMath::Clamp(static_cast<double>(SurfaceHistoryAngleThreshold), 0.1, 180.0);
    const double eventDot = FMath::Cos(FMath::DegreesToRadians(angleThreshold));
    const double periodicDot = FMath::Cos(FMath::DegreesToRadians(0.25));

    auto directionChanged = [](const FVector& a, const FVector& b, double threshold)
    {
        const bool bAValid = a.IsNearlyZero() == false && a.ContainsNaN() == false;
        const bool bBValid = b.IsNearlyZero() == false && b.ContainsNaN() == false;
        if (bAValid != bBValid)
        {
            return true;
        }
        return bAValid == true
            && FVector::DotProduct(a.GetSafeNormal(), b.GetSafeNormal()) < threshold;
    };

    auto angleDegrees = [](const FVector& a, const FVector& b)
    {
        if (a.IsNearlyZero() || b.IsNearlyZero() || a.ContainsNaN() || b.ContainsNaN())
        {
            return -1.0;
        }
        const double dot = FMath::Clamp(FVector::DotProduct(a.GetSafeNormal(), b.GetSafeNormal()), -1.0, 1.0);
        return FMath::RadiansToDegrees(FMath::Acos(dot));
    };

    auto positionChanged = [positionThresholdSquared](const FVector& a, const FVector& b)
    {
        const double distanceSquared = FVector::DistSquared(a, b);
        return distanceSquared > UE_SMALL_NUMBER && distanceSquared >= positionThresholdSquared;
    };

    auto encode = [](const FVector& value, double scale)
    {
        if (value.ContainsNaN() == true)
        {
            return FString(TEXT("-"));
        }
        return FString::Printf(TEXT("%.0f,%.0f,%.0f"), value.X * scale, value.Y * scale, value.Z * scale);
    };

    const FVector capsulePosition = ExternalSurfaceDebugCapsuleTransform.GetLocation();
    const FVector capsuleNormal = ExternalSurfaceDebugCapsuleTransform.GetRotation().GetAxisZ();
    const FVector capsuleForward = ExternalSurfaceDebugCapsuleTransform.GetRotation().GetAxisX();

    const bool bModeChanged = bHasHistoryCapsule == false
        || bWasHistorySurfaceActive != bIsExternalSurfaceDebugActive
        || bWasHistoryMixedPath != bIsExternalSurfaceDebugMixedPath;

    auto capsuleRotationChanged = [&](double threshold)
    {
        return directionChanged(capsuleNormal, LastHistoryCapsuleTransform.GetRotation().GetAxisZ(), threshold)
            || directionChanged(capsuleForward, LastHistoryCapsuleTransform.GetRotation().GetAxisX(), threshold)
            || directionChanged(ExternalSurfaceDebugHeadNormal, LastHistoryHeadNormal, threshold)
            || directionChanged(ExternalSurfaceDebugHeadForward, LastHistoryHeadForward, threshold);
    };

    const bool bCapsulePeriodic = now - LastHistoryCapsuleTime >= interval
        && (positionChanged(capsulePosition, LastHistoryCapsuleTransform.GetLocation())
            || positionChanged(ExternalSurfaceDebugHeadPosition, LastHistoryHeadPosition)
            || capsuleRotationChanged(periodicDot));

    const bool bCapsuleChanged = bModeChanged || capsuleRotationChanged(eventDot) || bCapsulePeriodic;

    const auto& meshPose = mesh->GetComponentSpaceTransforms();
    TArray<FString> pendingRows;

    for (const FExternalSurfaceDebugSample& sample : ExternalSurfaceDebugSamples)
    {
        if (sample.MeshBoneIndex == INDEX_NONE)
        {
            continue;
        }

        const FName boneName = mesh->GetBoneName(sample.MeshBoneIndex);
        if (SurfaceHistoryBoneFilter.IsNone() == false)
        {
            if (boneName != SurfaceHistoryBoneFilter)
            {
                continue;
            }
        }
        else if (sample.bIsHead == false && sample.ChainBoneIndex % stride != 0)
        {
            continue;
        }

        FVector meshNormal = FVector::ZeroVector;
        FVector meshForward = FVector::ZeroVector;
        const bool bHasMeshPose = meshPose.IsValidIndex(sample.MeshBoneIndex);
        if (bHasMeshPose == true)
        {
            const FQuat& boneRotation = meshPose[sample.MeshBoneIndex].GetRotation();
            meshNormal = ExternalSurfaceDebugComponentTransform.TransformVectorNoScale(
                boneRotation.RotateVector(sample.LocalUp)).GetSafeNormal();
            meshForward = ExternalSurfaceDebugComponentTransform.TransformVectorNoScale(
                boneRotation.RotateVector(sample.LocalForward)).GetSafeNormal();
        }

        const double normalError = sample.bHasTargetFrame
            ? angleDegrees(sample.TargetNormal, sample.AppliedFrameNormal) : -1.0;
        const double forwardError = angleDegrees(sample.TargetForward, sample.AppliedForward);
        const bool bHasFrameError = sample.bHasTargetFrame == true
            && (normalError >= angleThreshold || forwardError >= angleThreshold);

        const FCompactSurfaceHistoryBoneState* prior = CompactSurfaceHistoryBones.Find(sample.MeshBoneIndex);
        bool bEmitBone = bModeChanged || prior == nullptr;

        if (bEmitBone == false && prior != nullptr)
        {
            const FExternalSurfaceDebugSample& previous = prior->Sample;

            auto boneRotationChanged = [&](double threshold)
            {
                return directionChanged(sample.PathNormal, previous.PathNormal, threshold)
                    || directionChanged(sample.BlendedNormal, previous.BlendedNormal, threshold)
                    || directionChanged(sample.TargetNormal, previous.TargetNormal, threshold)
                    || directionChanged(sample.AppliedNormal, previous.AppliedNormal, threshold)
                    || directionChanged(sample.AppliedFrameNormal, previous.AppliedFrameNormal, threshold)
                    || directionChanged(sample.PathForward, previous.PathForward, threshold)
                    || directionChanged(sample.TargetForward, previous.TargetForward, threshold)
                    || directionChanged(sample.AppliedForward, previous.AppliedForward, threshold)
                    || directionChanged(meshNormal, prior->MeshNormal, threshold)
                    || directionChanged(meshForward, prior->MeshForward, threshold);
            };

            const bool bStateChanged = sample.bIsHead != previous.bIsHead
                || sample.bHasTargetFrame != previous.bHasTargetFrame
                || sample.bIsOutputWritten != previous.bIsOutputWritten
                || bHasMeshPose != prior->bHasMeshPose
                || bHasFrameError != prior->bHasFrameError
                || FMath::Abs(sample.Weight - previous.Weight) > 0.001f;
            const bool bPeriodicChanged = now - prior->Time >= interval
                && (positionChanged(sample.PathPosition, previous.PathPosition)
                    || positionChanged(sample.BonePosition, previous.BonePosition)
                    || FMath::Abs(sample.DistanceFromHead - previous.DistanceFromHead) >= FMath::Max(0.1, positionThreshold)
                    || boneRotationChanged(periodicDot));

            bEmitBone = bStateChanged || boneRotationChanged(eventDot) || bPeriodicChanged;
        }

        if (bEmitBone == false)
        {
            continue;
        }

        const int32 flags = (sample.bIsHead ? 1 : 0) | (sample.bHasTargetFrame ? 2 : 0)
            | (sample.bIsOutputWritten ? 4 : 0) | (bHasMeshPose ? 8 : 0) | (bHasFrameError ? 16 : 0);

        pendingRows.Add(FString::Printf(TEXT("B|%u|%llu|%s|%d|%.0f|%.0f|%s|%s|%s|%s|%s|%s|%s|%s|%s|%s|%s|%s|%.0f|%.0f"),
            meshId, static_cast<unsigned long long>(ExternalSurfaceDebugSnapshotFrame),
            *boneName.ToString(), flags, sample.DistanceFromHead * 10.0, static_cast<double>(sample.Weight) * 1000.0,
            *encode(sample.PathPosition, 10.0), *encode(sample.BonePosition, 10.0),
            *encode(sample.PathNormal, 1000.0), *encode(sample.BlendedNormal, 1000.0),
            *encode(sample.TargetNormal, 1000.0), *encode(sample.AppliedNormal, 1000.0),
            *encode(sample.AppliedFrameNormal, 1000.0), *encode(sample.PathForward, 1000.0),
            *encode(sample.TargetForward, 1000.0), *encode(sample.AppliedForward, 1000.0),
            *(bHasMeshPose ? encode(meshNormal, 1000.0) : FString(TEXT("-"))),
            *(bHasMeshPose ? encode(meshForward, 1000.0) : FString(TEXT("-"))),
            normalError >= 0.0 ? normalError * 10.0 : -1.0,
            forwardError >= 0.0 ? forwardError * 10.0 : -1.0));

        FCompactSurfaceHistoryBoneState& state = CompactSurfaceHistoryBones.FindOrAdd(sample.MeshBoneIndex);
        state.Sample = sample;
        state.MeshNormal = meshNormal;
        state.MeshForward = meshForward;
        state.bHasMeshPose = bHasMeshPose;
        state.bHasFrameError = bHasFrameError;
        state.Time = now;
    }

    if (bCapsuleChanged == false && pendingRows.IsEmpty())
    {
        return;
    }

    UE_LOG(LogTemp, Log, TEXT("[SH] C|%u|%llu|%.0f|%d|%d|%s|%s|%s|%s|%s|%s"),
        meshId, static_cast<unsigned long long>(ExternalSurfaceDebugSnapshotFrame),
        (now - SurfaceHistoryStartTime) * 1000.0,
        static_cast<int32>(bIsExternalSurfaceDebugActive), static_cast<int32>(bIsExternalSurfaceDebugMixedPath),
        *encode(capsulePosition, 10.0), *encode(capsuleNormal, 1000.0), *encode(capsuleForward, 1000.0),
        *encode(ExternalSurfaceDebugHeadPosition, 10.0), *encode(ExternalSurfaceDebugHeadNormal, 1000.0),
        *encode(ExternalSurfaceDebugHeadForward, 1000.0));

    const FTransform currentMeshTransform = mesh->GetComponentTransform();
    const FTransform& preTransform = ExternalSurfaceDebugPreUpdateTransform;
    const FTransform& evalTransform = ExternalSurfaceDebugComponentTransform;
    const double preEvalAngle = FMath::RadiansToDegrees(preTransform.GetRotation().AngularDistance(evalTransform.GetRotation()));
    const double evalNowAngle = FMath::RadiansToDegrees(evalTransform.GetRotation().AngularDistance(currentMeshTransform.GetRotation()));
    UE_LOG(LogTemp, Log, TEXT("[SH] X|%u|%llu|%llu|%llu|%s|%s|%s|%s|%s|%s|%s|%s|%s|%.0f|%.0f"),
        meshId, static_cast<unsigned long long>(ExternalSurfaceDebugSnapshotFrame),
        static_cast<unsigned long long>(ExternalSurfaceDebugVisualPoseFrame),
        static_cast<unsigned long long>(GFrameCounter),
        *encode(preTransform.GetLocation(), 10.0), *encode(preTransform.GetRotation().GetAxisZ(), 1000.0),
        *encode(preTransform.GetRotation().GetAxisX(), 1000.0),
        *encode(evalTransform.GetLocation(), 10.0), *encode(evalTransform.GetRotation().GetAxisZ(), 1000.0),
        *encode(evalTransform.GetRotation().GetAxisX(), 1000.0),
        *encode(currentMeshTransform.GetLocation(), 10.0), *encode(currentMeshTransform.GetRotation().GetAxisZ(), 1000.0),
        *encode(currentMeshTransform.GetRotation().GetAxisX(), 1000.0), preEvalAngle * 10.0, evalNowAngle * 10.0);

    for (const FString& row : pendingRows)
    {
        UE_LOG(LogTemp, Log, TEXT("[SH] %s"), *row);
    }

    LastHistoryCapsuleTransform = ExternalSurfaceDebugCapsuleTransform;
    LastHistoryHeadPosition = ExternalSurfaceDebugHeadPosition;
    LastHistoryHeadNormal = ExternalSurfaceDebugHeadNormal;
    LastHistoryHeadForward = ExternalSurfaceDebugHeadForward;
    bWasHistorySurfaceActive = bIsExternalSurfaceDebugActive;
    bWasHistoryMixedPath = bIsExternalSurfaceDebugMixedPath;
    bHasHistoryCapsule = true;
    LastHistoryCapsuleTime = now;
#endif
}

void FKMAnimNode_SpineFollow::FlushSurfaceBoneDebug(const USkeletalMeshComponent* mesh, const AActor* owner)
{
#if !UE_BUILD_SHIPPING
    // FlushCompactSurfaceHistory(mesh, owner);
    const bool bLegacyDebug = DrawSampledSurfaceNormalDebug == true || DrawBlendedSurfaceNormalDebug == true
        || DrawTargetSurfaceNormalDebug == true || DrawAppliedSurfaceNormalDebug == true
        || DrawSurfaceForwardDebug == true || DrawFinalMeshSurfaceNormalDebug == true;

    if (bLegacyDebug == false || mesh == nullptr || ExternalSurfaceDebugSamples.IsEmpty())
    {
        ExternalSurfaceDebugSamples.Reset();
        if (LogSurfaceBoneDebug == false)
        {
            NextSurfaceDebugLogTime = 0.0;
        }
        return;
    }

    const double now = FPlatformTime::Seconds();
    const bool bLog = false;
    if (bLog == true)
    {
        NextSurfaceDebugLogTime = now + FMath::Max(0.0, static_cast<double>(SurfaceDebugLogInterval));
        UE_LOG(LogTemp, Log, TEXT("[SegmentSurfaceFrame] Frame=%llu Owner=%s Surface=%d MixedPath=%d CapsulePos=%s CapsuleUp=%s CapsuleForward=%s HeadPos=%s HeadUp=%s HeadForward=%s Bones=%d"),
            static_cast<unsigned long long>(ExternalSurfaceDebugSnapshotFrame), *GetNameSafe(owner),
            static_cast<int32>(bIsExternalSurfaceDebugActive), static_cast<int32>(bIsExternalSurfaceDebugMixedPath),
            *ExternalSurfaceDebugCapsuleTransform.GetLocation().ToCompactString(),
            *ExternalSurfaceDebugCapsuleTransform.GetRotation().GetAxisZ().ToCompactString(),
            *ExternalSurfaceDebugCapsuleTransform.GetRotation().GetAxisX().ToCompactString(),
            *ExternalSurfaceDebugHeadPosition.ToCompactString(), *ExternalSurfaceDebugHeadNormal.ToCompactString(),
            *ExternalSurfaceDebugHeadForward.ToCompactString(), ExternalSurfaceDebugSamples.Num());
    }
    else if (LogSurfaceBoneDebug == false)
    {
        NextSurfaceDebugLogTime = 0.0;
    }

    const auto& meshPose = mesh->GetComponentSpaceTransforms();

    auto angleDegrees = [](const FVector& a, const FVector& b)
    {
        if (a.IsNearlyZero() || b.IsNearlyZero())
        {
            return -1.0;
        }
        return FMath::RadiansToDegrees(FMath::Acos(FMath::Clamp(
            FVector::DotProduct(a.GetSafeNormal(), b.GetSafeNormal()), -1.0, 1.0)));
    };

#if ENABLE_DRAW_DEBUG
    UWorld* world = mesh->GetWorld();
    const double length = FMath::Max(1.0, static_cast<double>(SurfaceDebugArrowLength));
    auto drawArrow = [world, length](const FVector& position, const FVector& direction, const FColor& color, double scale)
    {
        if (world != nullptr && position.ContainsNaN() == false && direction.ContainsNaN() == false
            && direction.IsNearlyZero() == false)
        {
            DrawDebugDirectionalArrow(world, position, position + direction.GetSafeNormal() * (length * scale),
                6.0f, color, false, -1.0f, 0, 2.0f);
        }
    };
#endif

    for (const FExternalSurfaceDebugSample& sample : ExternalSurfaceDebugSamples)
    {
        const FName boneName = sample.MeshBoneIndex >= 0 ? mesh->GetBoneName(sample.MeshBoneIndex) : NAME_None;
        const bool bLogBone = bLog == true && (SurfaceDebugLogBone.IsNone() || SurfaceDebugLogBone == boneName);
        const bool bHasMeshPose = meshPose.IsValidIndex(sample.MeshBoneIndex);
        FVector meshNormal = FVector::ZeroVector;
        FVector meshForward = FVector::ZeroVector;
#if ENABLE_DRAW_DEBUG
        FVector meshPosition = sample.BonePosition;
        const bool bDrawBone = sample.bIsHead == true
            || sample.ChainBoneIndex % FMath::Max(1, SurfaceDebugBoneStride) == 0;
#endif
        if (bHasMeshPose == true && (DrawFinalMeshSurfaceNormalDebug == true || bLogBone == true))
        {
            const FTransform& bone = meshPose[sample.MeshBoneIndex];
#if ENABLE_DRAW_DEBUG
            meshPosition = ExternalSurfaceDebugComponentTransform.TransformPosition(bone.GetLocation());
#endif
            meshNormal = ExternalSurfaceDebugComponentTransform.TransformVectorNoScale(
                bone.GetRotation().RotateVector(sample.LocalUp)).GetSafeNormal();
            meshForward = ExternalSurfaceDebugComponentTransform.TransformVectorNoScale(
                bone.GetRotation().RotateVector(sample.LocalForward)).GetSafeNormal();
        }

#if ENABLE_DRAW_DEBUG
        if (bDrawBone == true)
        {
            if (DrawSampledSurfaceNormalDebug == true)
            {
                drawArrow(sample.PathPosition, sample.PathNormal, FColor::Green, 1.0);
            }
            if (DrawBlendedSurfaceNormalDebug == true)
            {
                drawArrow(sample.BonePosition, sample.BlendedNormal, FColor(255, 145, 0), 0.8);
            }
            if (DrawTargetSurfaceNormalDebug == true && sample.bHasTargetFrame == true)
            {
                drawArrow(sample.BonePosition, sample.TargetNormal, FColor::Red, 0.65);
            }
            if (DrawAppliedSurfaceNormalDebug == true)
            {
                drawArrow(sample.BonePosition, sample.AppliedNormal, FColor::Magenta, 1.15);
            }
            if (DrawSurfaceForwardDebug == true)
            {
                drawArrow(sample.PathPosition, sample.PathForward, FColor(90, 225, 90), 0.7);
                drawArrow(sample.BonePosition, sample.TargetForward, FColor(70, 170, 255), 0.85);
                drawArrow(sample.BonePosition, sample.AppliedForward, FColor(185, 100, 255), 1.15);
            }
            if (DrawFinalMeshSurfaceNormalDebug == true && bHasMeshPose == true)
            {
                drawArrow(meshPosition, meshNormal, FColor::White, 1.3);
            }
        }
#endif

        if (bLogBone == true)
        {
            UE_LOG(LogTemp, Log, TEXT("[SegmentSurfaceBone] Frame=%llu Owner=%s Bone=%s MeshIndex=%d Chain=%d Index=%d Head=%d Distance=%.2f Weight=%.3f OutputWritten=%d TargetFrame=%d PathPos=%s BonePos=%s PathNormal=%s BlendedNormal=%s TargetNormal=%s AppliedNormal=%s AppliedFrameNormal=%s InputNormal=%s PathForward=%s TargetForward=%s AppliedForward=%s InputForward=%s NormalError=%.2f FrameNormalError=%.2f ForwardError=%.2f MeshPose=%d PreviousMeshNormal=%s PreviousMeshForward=%s"),
                static_cast<unsigned long long>(ExternalSurfaceDebugSnapshotFrame), *GetNameSafe(owner),
                *boneName.ToString(), sample.MeshBoneIndex, sample.ChainIndex, sample.ChainBoneIndex,
                static_cast<int32>(sample.bIsHead), sample.DistanceFromHead, sample.Weight,
                static_cast<int32>(sample.bIsOutputWritten), static_cast<int32>(sample.bHasTargetFrame),
                *sample.PathPosition.ToCompactString(), *sample.BonePosition.ToCompactString(),
                *sample.PathNormal.ToCompactString(), *sample.BlendedNormal.ToCompactString(),
                *sample.TargetNormal.ToCompactString(), *sample.AppliedNormal.ToCompactString(),
                *sample.AppliedFrameNormal.ToCompactString(), *sample.InputNormal.ToCompactString(),
                *sample.PathForward.ToCompactString(), *sample.TargetForward.ToCompactString(),
                *sample.AppliedForward.ToCompactString(), *sample.InputForward.ToCompactString(),
                angleDegrees(sample.BlendedNormal, sample.AppliedNormal),
                sample.bHasTargetFrame ? angleDegrees(sample.TargetNormal, sample.AppliedFrameNormal) : -1.0,
                angleDegrees(sample.TargetForward, sample.AppliedForward), static_cast<int32>(bHasMeshPose),
                *meshNormal.ToCompactString(), *meshForward.ToCompactString());
        }
    }

    ExternalSurfaceDebugSamples.Reset();
#endif
}

void FKMAnimNode_SpineFollow::FlushSegmentTrace(const USkeletalMeshComponent* mesh, const AActor* owner)
{
#if !UE_BUILD_SHIPPING
    if (bIsLoggingSegmentTrace == false || mesh == nullptr || owner == nullptr)
    {
        PreviousSegmentTrace = FSegmentTraceFrame();
        return;
    }

    if (bIsSegmentTraceEnabled == false || SegmentTrace.Bones.IsEmpty() == true)
    {
        if (PreviousSegmentTrace.Bones.IsEmpty() == false)
        {
            UE_LOG(LogTemp, Log, TEXT("[SegmentTrace] %s Gap"), *GetNameSafe(owner));
            PreviousSegmentTrace = FSegmentTraceFrame();
        }
        return;
    }

    const FSegmentTraceFrame& current = SegmentTrace;
    const FSegmentTraceFrame& previous = PreviousSegmentTrace;
    if (previous.Bones.Num() != current.Bones.Num())
    {
        UE_LOG(LogTemp, Log, TEXT("[SegmentTrace] %s Ready Bones=%d Path=%u/%d Surface=%d Mixed=%d"),
            *GetNameSafe(owner), current.Bones.Num(), current.PathRevision, current.PathPoints,
            static_cast<int32>(current.bIsSurface), static_cast<int32>(current.bIsMixed));
        Swap(PreviousSegmentTrace, SegmentTrace);
        return;
    }

    const auto angle = [](const FQuat& a, const FQuat& b)
    {
        return FMath::RadiansToDegrees(2.0 * FMath::Acos(FMath::Clamp(FMath::Abs(a | b), 0.0, 1.0)));
    };
    const auto normalAngle = [](const FVector& a, const FVector& b)
    {
        return FMath::RadiansToDegrees(FMath::Acos(FMath::Clamp(FVector::DotProduct(a, b), -1.0, 1.0)));
    };

    const double rootMove = FVector::Dist(current.Root, previous.Root);
    const double headMove = FVector::Dist(current.Head, previous.Head);
    const double headTurn = normalAngle(current.Forward, previous.Forward);
    const double headNormal = normalAngle(current.Normal, previous.Normal);
    const bool bPathReset = current.PathRevision != previous.PathRevision;
    const bool bTransition = current.bIsSurface != previous.bIsSurface || current.bIsMixed != previous.bIsMixed;
    const double timeScale = FMath::Max(1.0, current.DeltaTime * 60.0);
    const double positionThreshold = 10.0 * timeScale;
    const double angleThreshold = 12.0 * timeScale;

    int32 worstIndex = INDEX_NONE;
    double worstScore = 0.0;
    double pathMove = 0.0, targetMove = 0.0, outputMove = 0.0, targetTurn = -1.0, filteredTurn = -1.0;
    double outputTurn = 0.0, positionError = 0.0, frameError = -1.0, lengthError = 0.0, boneNormal = 0.0;

    for (int32 index = 0; index < current.Bones.Num(); ++index)
    {
        const FSegmentTraceBone& a = current.Bones[index];
        const FSegmentTraceBone& b = previous.Bones[index];
        if (a.ChainIndex != b.ChainIndex || a.MeshIndex != b.MeshIndex || a.BoneIndex != b.BoneIndex)
        {
            continue;
        }

        const double rawMove = FVector::Dist(a.TargetPosition, b.TargetPosition);
        const double actualMove = FVector::Dist(a.OutputPosition, b.OutputPosition);
        const double rawTurn = a.bHasFrame == true && b.bHasFrame == true ? angle(a.TargetFrame, b.TargetFrame) : -1.0;
        const double blendTurn = a.bHasFrame == true && b.bHasFrame == true ? angle(a.FilteredFrame, b.FilteredFrame) : -1.0;
        const double actualTurn = angle(a.OutputRotation, b.OutputRotation);
        const double normalDelta = normalAngle(a.Normal, b.Normal);
        const double chordError = a.BoneIndex > 0 && index > 0
            && current.Bones[index - 1].ChainIndex == a.ChainIndex
            ? FMath::Abs(FVector::Dist(a.OutputPosition, current.Bones[index - 1].OutputPosition) - a.ExpectedLength) : 0.0;
        const double score = FMath::Max(
            FMath::Max(rawMove, actualMove) / positionThreshold,
            FMath::Max(FMath::Max(rawTurn, blendTurn), FMath::Max(actualTurn, normalDelta)) / angleThreshold);
        if (worstIndex == INDEX_NONE || score > worstScore)
        {
            worstIndex = index;
            worstScore = score;
            pathMove = FVector::Dist(a.PathPosition, b.PathPosition);
            targetMove = rawMove;
            outputMove = actualMove;
            targetTurn = rawTurn;
            filteredTurn = blendTurn;
            outputTurn = actualTurn;
            positionError = FVector::Dist(a.TargetPosition, a.OutputPosition);
            frameError = a.bHasFrame == true ? angle(a.TargetFrame, a.FilteredFrame) : -1.0;
            lengthError = chordError;
            boneNormal = normalDelta;
        }
    }

    if (worstIndex != INDEX_NONE && (worstScore >= 1.0 || bPathReset == true || bTransition == true
        || current.bIsLinkReset == true || headNormal >= angleThreshold || headTurn >= angleThreshold
        || FMath::Max(rootMove, headMove) >= 10.0 * timeScale))
    {
        const FSegmentTraceBone& bone = current.Bones[worstIndex];
        const auto neighborMove = [&](int32 index)
        {
            if (current.Bones.IsValidIndex(index) == false
                || current.Bones[index].ChainIndex != bone.ChainIndex
                || current.Bones[index].MeshIndex != previous.Bones[index].MeshIndex)
            {
                return -1.0;
            }
            return FVector::Dist(current.Bones[index].OutputPosition, previous.Bones[index].OutputPosition);
        };
        UE_LOG(LogTemp, Log, TEXT("[SegmentTrace] %s F=%llu dt=%.1f S=%d/%d Reset=%d/%d P=%d Root=%.1f Head=%.1f/%.1f/%.1f Bone=%s(%d:%d) Pos=%.1f/%.1f Rot=%.1f/%.1f/%.1f N=%.1f Err=%.1f/%.1f/%.1f Near=%.1f/%.1f Arc=%.1f Limit=%.1f/%d"),
            *GetNameSafe(owner), static_cast<unsigned long long>(current.Frame), current.DeltaTime * 1000.0,
            static_cast<int32>(current.bIsSurface), static_cast<int32>(current.bIsMixed),
            static_cast<int32>(bPathReset), static_cast<int32>(current.bIsLinkReset), current.PathPoints,
            rootMove, headMove, headTurn, headNormal,
            *(bone.MeshIndex != INDEX_NONE ? mesh->GetBoneName(bone.MeshIndex) : NAME_None).ToString(), bone.ChainIndex, bone.BoneIndex,
            targetMove, outputMove, targetTurn, filteredTurn, outputTurn, boneNormal, positionError, frameError, lengthError,
            neighborMove(worstIndex - 1), neighborMove(worstIndex + 1),
            pathMove, current.PositionStepLimit, current.LimitedBoneCount);
    }
    Swap(PreviousSegmentTrace, SegmentTrace);
#endif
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
    FlushSegmentTrace(mesh, owner);
    SegmentTrace.Bones.Reset();
    bIsSegmentTraceEnabled = false;
    FlushSurfaceBoneDebug(mesh, owner);
    const UKMSegmentMoverComponent* mover = owner
        ? owner->FindComponentByClass<UKMSegmentMoverComponent>() : nullptr;
#if ENABLE_DRAW_DEBUG
    if (DrawExternalPathDebug && mesh && mesh->GetWorld())
    {
        for (const FExternalDebugPoint& point : ExternalDebugPoints)
        {
            DrawDebugSphere(mesh->GetWorld(), point.Position, point.Radius, 8, point.Color, false, -1.0f, 0, 1.0f);
        }
    }
#endif
    ExternalDebugPoints.Reset();

    if (!mover || !mover->HasHeadPath())
    {
        return;
    }

    ExternalDebugRootTarget = mover->GetRootPathTarget();
    bIsExternalSurfaceHeadActive = mover->IsSurfaceMovementActive();
    bIsExternalSurfacePath = bIsExternalSurfaceHeadActive;
    const TArray<FKMSegmentPathPoint> history = mover->GetHeadPathHistory();
    KMSpineFollowNormalizeUp(mover->GetHeadWorldDirection(), FVector::ForwardVector, ExternalHeadDirection);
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
        KMSpineFollowNormalizeUp(point.Normal, FVector::UpVector, normal);
        if (FVector::DotProduct(normal, FVector::UpVector) < 0.9999)
        {
            bIsExternalSurfacePath = true;
        }
        ExternalHistory.Add({point.Position, normal, FVector::ZeroVector});
    }

    if (ExternalHistory.IsEmpty() == false
        && FVector::DotProduct(ExternalHistory.Last().Normal, FVector::UpVector) < 0.9999)
    {
        bIsExternalSurfaceHeadActive = true;
    }

    if (bIsExternalSurfacePath && SurfaceNormalBlendDistance > UE_SMALL_NUMBER)
    {
        BuildExternalSurfaceNormalIntegral();
    }

#if !UE_BUILD_SHIPPING
    bIsSegmentTraceEnabled = bIsLoggingSegmentTrace == true
        && mesh != nullptr && mesh->GetWorld() != nullptr
        && mesh->GetWorld()->IsGameWorld() == true && ExternalHistory.IsEmpty() == false;
    if (bIsSegmentTraceEnabled == true)
    {
        SegmentTrace.Frame = GFrameCounter;
        SegmentTrace.PathRevision = mover->GetHeadPathRevision();
        SegmentTrace.PathPoints = ExternalHistory.Num();
        SegmentTrace.Root = mover->GetCapsuleSurfaceDebugTransform().GetLocation();
        SegmentTrace.Head = ExternalHistory.Last().Position;
        SegmentTrace.Normal = ExternalHistory.Last().Normal;
        SegmentTrace.Forward = ExternalHeadDirection;
        SegmentTrace.bIsSurface = mover->IsSurfaceMovementActive();
        SegmentTrace.bIsMixed = bIsExternalSurfacePath;
    }
#endif

    if (IsSurfaceBoneDebugEnabled() == true && ExternalHistory.IsEmpty() == false)
    {
        ExternalSurfaceDebugSnapshotFrame = GFrameCounter;
        ExternalSurfaceDebugSnapshotTime = FPlatformTime::Seconds();
        ExternalSurfaceDebugCapsuleTransform = mover->GetCapsuleSurfaceDebugTransform();
        ExternalSurfaceDebugPreUpdateTransform = mesh->GetComponentTransform();
        ExternalSurfaceDebugVisualPoseFrame = mover->GetSegmentVisualPoseFrame();
        ExternalSurfaceDebugHeadPosition = ExternalHistory.Last().Position;
        ExternalSurfaceDebugHeadNormal = ExternalHistory.Last().Normal;
        ExternalSurfaceDebugHeadForward = ExternalHeadDirection;
        bIsExternalSurfaceDebugActive = mover->IsSurfaceMovementActive();
        bIsExternalSurfaceDebugMixedPath = bIsExternalSurfacePath;
    }
}

void FKMAnimNode_SpineFollow::BuildExternalSurfaceNormalIntegral()
{
    // Integral of linearly interpolated normals over arc length. Zero-length
    // corner samples are permitted and have zero measure. This gives smooth
    // spatial averaging even when the raw contact normal jumps at a corner.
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
        ExternalNormalIntegrals[index] = ExternalNormalIntegrals[index - 1]
            + (older.Normal + newer.Normal) * (0.5 * length);
    }
}

FVector FKMAnimNode_SpineFollow::EvaluateExternalNormalIntegral(double distance) const
{
    if (ExternalArcLengths.IsEmpty())
    {
        return FVector::ZeroVector;
    }
    // Extend the oldest and newest normals outside the stored trail; the
    // smoothing window stays constant even at its endpoints.
    if (distance <= 0.0)
    {
        return ExternalHistory[0].Normal * distance;
    }
    const double total = ExternalArcLengths.Last();
    if (distance >= total)
    {
        return ExternalNormalIntegrals.Last() + ExternalHistory.Last().Normal * (distance - total);
    }

    // Upper bound: pick the newest of duplicate-distance samples, so a
    // zero-length normal change never causes division by zero.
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

FVector FKMAnimNode_SpineFollow::GetBlendedExternalSurfaceNormal(
    double distanceFromHead, const FVector& fallback) const
{
    const double radius = FMath::Clamp(static_cast<double>(SurfaceNormalBlendDistance), 0.0, 200.0);
    if (radius <= UE_SMALL_NUMBER || ExternalArcLengths.Num() < 2
        || ExternalNormalIntegrals.Num() != ExternalArcLengths.Num())
    {
        return fallback;
    }
    const double center = ExternalArcLengths.Last() - distanceFromHead;
    const FVector integral = EvaluateExternalNormalIntegral(center + radius)
        - EvaluateExternalNormalIntegral(center - radius);
    const FVector blended = (integral / (2.0 * radius)).GetSafeNormal(UE_SMALL_NUMBER, fallback);
    // A very short multi-face path may average opposite normals to zero or
    // beyond a hemisphere. Never turn the dorsal axis into the support.
    return FVector::DotProduct(blended, fallback) >= 0.0 ? blended : fallback;
}

FVector FKMAnimNode_SpineFollow::ResolveSurfaceRotationUp(const FVector& forward,
    const FVector& normal, const FVector& stableUp, const FVector& adjacentNormal) const
{
    const FVector projected = FVector::VectorPlaneProject(normal, forward);
    const double magnitude = projected.Size();
    const FVector desired = projected.GetSafeNormal();

    // Near a tangent/normal singularity, transport the already solved frame
    // rather than picking an arbitrary world axis (which makes roll flip).
    FVector fallback = FVector::VectorPlaneProject(stableUp, forward).GetSafeNormal();
    if (fallback.IsNearlyZero())
    {
        fallback = FVector::VectorPlaneProject(adjacentNormal, forward).GetSafeNormal();
    }
    if (fallback.IsNearlyZero())
    {
        fallback = Perpendicular(forward);
    }
    if (magnitude >= 0.25)
    {
        return desired;
    }
    if (magnitude <= 0.05 || desired.IsNearlyZero())
    {
        return fallback;
    }
    const double t = FMath::Clamp((magnitude - 0.05) / 0.20, 0.0, 1.0);
    const double alpha = t * t * (3.0 - 2.0 * t);
    return InterpolateNormal(fallback, desired, forward, alpha);
}

FQuat FKMAnimNode_SpineFollow::LimitExternalHeadRotation(
    FKMSpineFollowChainRuntime& runtime, const FQuat& desiredWorld,
    const FVector& positionWorld, float deltaTime, bool bIsSurfaceRotation) const
{
    FQuat result = desiredWorld.GetNormalized();
    const double turnSpeed = FMath::Max(0.0, static_cast<double>(SurfaceHeadTurnSpeed));
    if (bIsSurfaceRotation && runtime.bHasExternalSurfaceHeadRotation
        && FVector::Dist(positionWorld, runtime.ExternalSurfaceHeadWorldPosition) <= FMath::Max(1.0, static_cast<double>(TeleportDistance))
        && ResetPath == false && turnSpeed > UE_SMALL_NUMBER)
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
    runtime.bHasExternalSurfaceHeadRotation = true;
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
    const double angleLimit = FMath::Acos(FMath::Clamp(1.0
        - (FMath::Square(allowedStep) - FMath::Square(minimumStep)) / (2.0 * distance * length), -1.0, 1.0));
    const double targetAngle = FMath::Acos(FMath::Clamp(FVector::DotProduct(nearestDirection, targetDirection), -1.0, 1.0));
    if (targetAngle <= angleLimit)
    {
        return target;
    }

    FVector axis = FVector::CrossProduct(nearestDirection, targetDirection).GetSafeNormal();
    if (axis.IsNearlyZero() == true)
    {
        axis = FVector::VectorPlaneProject(up, nearestDirection).GetSafeNormal();
        if (axis.IsNearlyZero() == true)
        {
            axis = Perpendicular(nearestDirection);
        }
    }

    return parent + FQuat(axis, angleLimit).RotateVector(nearestDirection) * length;
}

FQuat FKMAnimNode_SpineFollow::BlendExternalLinkFrame(FKMSpineFollowLinkRuntime& runtime,
    const FVector& direction, const FVector& normal, const FVector& adjacentNormal,
    bool bSurface, double decay, double springStep, FQuat* outTargetFrame) const
{
    const bool bBlend = runtime.bIsValid == true
        && (bSurface == true || runtime.bWasSurface == true || runtime.bIsBlending == true);
    const FVector stableUp = runtime.bIsValid == true
        ? runtime.WorldFrame.GetAxisZ() : normal;
    const FVector up = ResolveSurfaceRotationUp(direction, normal, stableUp, adjacentNormal);
    const FQuat target = FQuat(FRotationMatrix::MakeFromXZ(direction, up)).GetNormalized();
    if (outTargetFrame != nullptr)
    {
        *outTargetFrame = target;
    }

    FQuat result = target;
    FQuat intermediate = target;
    if (bBlend == true)
    {
        const double stepWeight = springStep / (1.0 + springStep);
        const double responseWeight = FMath::Clamp((1.0 + springStep) * decay, 0.0, 1.0);
        const FQuat continuation = FQuat::Slerp(runtime.WorldFrame,
            runtime.IntermediateWorldFrame, stepWeight).GetNormalized();

        result = FQuat::Slerp(target, continuation, responseWeight).GetNormalized();
        intermediate = FQuat::Slerp(target, runtime.IntermediateWorldFrame, decay).GetNormalized();
    }

    runtime.bIsBlending = bBlend == true
        && (FMath::Abs(result | target) < 0.999999 || FMath::Abs(intermediate | target) < 0.999999);
    if (runtime.bIsBlending == false)
    {
        result = target;
        intermediate = target;
    }

    runtime.WorldFrame = result;
    runtime.IntermediateWorldFrame = intermediate;
    runtime.bWasSurface = bSurface;
    runtime.bIsValid = true;
    return result;
}

// Sample the recorded trail monotonically by arc length. Chord lengths are enforced by the body solver.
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
        : Node(node), Points(points), OlderIndex(points.Num() - 2),
          Position(points.Last().Position), Normal(points.Last().Normal),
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

void FKMAnimNode_SpineFollow::EvaluateExternalChains(
    FComponentSpacePoseContext& output,
    const FTransform& componentTransform,
    float deltaTime,
    TArray<FBoneTransform>& outBoneTransforms)
{
    if (ExternalHistory.IsEmpty() == true)
    {
        bHasExternalHeadPosition = false;
        for (FKMSpineFollowChainRuntime& runtime : RuntimeChains)
        {
            runtime.ExternalLinks.Reset();
            runtime.bHasExternalSurfaceHeadRotation = false;
            runtime.bWasExternalSurfaceHeadActive = false;
            runtime.bIsExternalSurfaceHeadReturnPending = false;
        }
        return;
    }

    // External mode supports one head-to-base branch and one base-to-tail
    // branch. FollowAhead selects the former; no prediction is performed.
    int32 frontIndex = INDEX_NONE;
    int32 rearIndex = INDEX_NONE;
    for (int32 chainIndex = 0; chainIndex < Chains.Num(); ++chainIndex)
    {
        const FKMSpineFollowChain& chain = Chains[chainIndex];
        FKMSpineFollowChainRuntime& runtime = RuntimeChains[chainIndex];
        if (chain.SolverMode != EKMSpineFollowSolverMode::ExternalPathHistory || runtime.BoneIndices.Num() < 2)
        {
            runtime.ExternalLinks.Reset();
            continue;
        }
        int32& selectedIndex = chain.FollowAhead ? frontIndex : rearIndex;
        if (selectedIndex != INDEX_NONE)
        {
            // Ambiguous mapping: do not emit a partially connected pose.
            bHasExternalHeadPosition = false;
            return;
        }
        selectedIndex = chainIndex;
        runtime.InputTransforms.Reset();
        for (const FCompactPoseBoneIndex boneIndex : runtime.BoneIndices)
        {
            runtime.InputTransforms.Add(output.Pose.GetComponentSpaceTransform(boneIndex));
        }
    }

    if (frontIndex == INDEX_NONE && rearIndex == INDEX_NONE)
    {
        bHasExternalHeadPosition = false;
        return;
    }

#if ENABLE_DRAW_DEBUG
    if (DrawExternalPathDebug)
    {
        ExternalDebugPoints.Add({ExternalDebugRootTarget, FColor::Yellow, 12.0f});

        // Locate the nearest shared ancestor, without changing either chain.
        if (frontIndex != INDEX_NONE && rearIndex != INDEX_NONE)
        {
            const FBoneContainer& requiredBones = output.Pose.GetPose().GetBoneContainer();
            TSet<int32> frontAncestors;
            FCompactPoseBoneIndex parent = requiredBones.GetParentBoneIndex(RuntimeChains[frontIndex].BoneIndices[0]);
            while (parent.GetInt() != INDEX_NONE)
            {
                frontAncestors.Add(parent.GetInt());
                parent = requiredBones.GetParentBoneIndex(parent);
            }
            parent = requiredBones.GetParentBoneIndex(RuntimeChains[rearIndex].BoneIndices[0]);
            while (parent.GetInt() != INDEX_NONE)
            {
                if (frontAncestors.Contains(parent.GetInt()))
                {
                    const FVector position = componentTransform.TransformPosition(
                        output.Pose.GetComponentSpaceTransform(parent).GetTranslation());
                    ExternalDebugPoints.Add({position, FColor::White, 10.0f});
                    break;
                }
                parent = requiredBones.GetParentBoneIndex(parent);
            }
        }
    }
#endif

    const bool bCaptureSurfaceDebug = IsSurfaceBoneDebugEnabled();
    if (bCaptureSurfaceDebug == true)
    {
        ExternalSurfaceDebugComponentTransform = componentTransform;
    }

    const FVector headPosition = ExternalHistory.Last().Position;
    const bool bResetExternalLinks = ResetPath == true || bHasExternalHeadPosition == false
        || FVector::DistSquared(headPosition, PreviousExternalHeadPosition)
            > FMath::Square(FMath::Max(1.0, static_cast<double>(TeleportDistance)));
    const double headTravel = bResetExternalLinks == false ? FVector::Dist(headPosition, PreviousExternalHeadPosition) : 0.0;
    PreviousExternalHeadPosition = headPosition;
    bHasExternalHeadPosition = true;
    if (bIsSegmentTraceEnabled == true)
    {
        SegmentTrace.DeltaTime = deltaTime;
        SegmentTrace.bIsLinkReset = bResetExternalLinks;
    }

    constexpr double bodyBlendTime = 0.1;
    constexpr double criticalResponse95 = 4.743864518;
    const double bodySpringStep = criticalResponse95
        * FMath::Max(0.0, static_cast<double>(deltaTime)) / bodyBlendTime;
    const double bodySpringDecay = FMath::Exp(-bodySpringStep);
    bool bHasPreviousBodyJoint = false;
    FVector previousRawWorld = FVector::ZeroVector;
    FVector previousFilteredWorld = FVector::ZeroVector;
    FVector previousBodyInputWorld = FVector::ZeroVector;
    FVector previousRawUp = FVector::UpVector;

    FExternalPathCursor cursor(*this, ExternalHistory, ExternalHeadDirection);
    auto worldPosition = [&componentTransform](const FTransform& transform)
    {
        return componentTransform.TransformPosition(transform.GetTranslation());
    };

    double totalLinkLength = 0.0;
    int32 linkCount = 0;
    for (int32 chainIndex = 0; chainIndex < Chains.Num(); ++chainIndex)
    {
        if (chainIndex != frontIndex && chainIndex != rearIndex)
        {
            continue;
        }
        const auto& inputs = RuntimeChains[chainIndex].InputTransforms;
        for (int32 index = 1; index < inputs.Num(); ++index)
        {
            totalLinkLength += FVector::Dist(worldPosition(inputs[index]), worldPosition(inputs[index - 1]));
            ++linkCount;
        }
    }
    const double correctionStep = totalLinkLength / FMath::Max(1, linkCount)
        * FMath::Max(0.0, static_cast<double>(deltaTime)) / bodyBlendTime;
    double maxBodyStep = headTravel + correctionStep;
    if (bIsSegmentTraceEnabled == true)
    {
        SegmentTrace.PositionStepLimit = maxBodyStep;
        SegmentTrace.LimitedBoneCount = 0;
    }

    // One continuous head-to-tail wave, including the virtual branch connector.
    const bool waveEnabled = EnableExternalWave && ExternalWaveAmplitude > UE_SMALL_NUMBER;
    const double waveLength = FMath::Max(1.0, static_cast<double>(ExternalWaveLength));
    const double fadeDistance = FMath::Max(1.0, static_cast<double>(ExternalWaveHeadFadeDistance));
    const FTransform& headInput = frontIndex != INDEX_NONE
        ? RuntimeChains[frontIndex].InputTransforms.Last()
        : RuntimeChains[rearIndex].InputTransforms[0];
    const double headInputZ = worldPosition(headInput).Z;

    // Walking remains on the exact V3 world-height path. For a mixed
    // floor/wall trail, measure anatomical height in the incoming skeleton's
    // dorsal frame, not World Z (which changes when the capsule rotates).
    const bool bFollowHeight = FollowExternalPathHeight || bIsExternalSurfacePath;
    const int32 headChainIndex = frontIndex != INDEX_NONE ? frontIndex : rearIndex;
    FVector poseUpCS;
    KMSpineFollowNormalizeUp(Chains[headChainIndex].ReferenceUp, FVector::UpVector, poseUpCS);
    const FVector poseUpWS = componentTransform.TransformVectorNoScale(poseUpCS)
        .GetSafeNormal(UE_SMALL_NUMBER, FVector::UpVector);
    const FVector headInputWS = worldPosition(headInput);
    double waveDistance = 0.0;
    bool hasPreviousWaveJoint = false;
    FVector previousWavePosition = FVector::ZeroVector;
    FVector previousInputPosition = FVector::ZeroVector;

    auto pathDistance = [&](const FTransform& a, const FTransform& b)
    {
        const FVector delta = worldPosition(a) - worldPosition(b);
        if (bFollowHeight && PreserveExternalPoseHeightProfile)
        {
            return bIsExternalSurfacePath
                ? FVector::VectorPlaneProject(delta, poseUpWS).Size()
                : FVector(delta.X, delta.Y, 0.0).Size();
        }
        return delta.Size();
    };
    auto advanceCursor = [&](double distance)
    {
        cursor.Advance(distance);
        waveDistance += distance;
    };

    auto solveChain = [&](int32 chainIndex, bool reverse)
    {
        const FKMSpineFollowChain& chain = Chains[chainIndex];
        FKMSpineFollowChainRuntime& runtime = RuntimeChains[chainIndex];
        const int32 count = runtime.BoneIndices.Num();
        const bool bSurfaceRotation = bIsExternalSurfacePath
            && chain.RotationMode == EKMSpineFollowRotationMode::SurfaceNormal;
        const int32 visualHeadIndex = reverse ? count - 1
            : (frontIndex == INDEX_NONE && chainIndex == rearIndex && FMath::Abs(chain.PathOffset) <= UE_SMALL_NUMBER
                ? 0 : INDEX_NONE);
        TArray<FVector> positions;
        TArray<FVector> normals;
        positions.SetNum(count);
        normals.SetNum(count);
        const int32 debugStart = bCaptureSurfaceDebug
            ? ExternalSurfaceDebugSamples.AddDefaulted(count) : INDEX_NONE;
        const int32 traceStart = bIsSegmentTraceEnabled == true
            ? SegmentTrace.Bones.AddDefaulted(count) : INDEX_NONE;

        for (int32 step = 0; step < count; ++step)
        {
            const int32 index = reverse ? count - 1 - step : step;
            if (step > 0)
            {
                const int32 previous = reverse ? index + 1 : index - 1;
                advanceCursor(pathDistance(runtime.InputTransforms[index], runtime.InputTransforms[previous]));
            }
            positions[index] = componentTransform.InverseTransformPosition(cursor.Position);

            if (bFollowHeight)
            {
                FVector targetWorld = cursor.Position;
                if (PreserveExternalPoseHeightProfile)
                {
                    if (bIsExternalSurfacePath)
                    {
                        const double anatomicalHeight = FVector::DotProduct(
                            worldPosition(runtime.InputTransforms[index]) - headInputWS, poseUpWS);
                        targetWorld += cursor.Normal * anatomicalHeight;
                    }
                    else
                    {
                        targetWorld.Z += worldPosition(runtime.InputTransforms[index]).Z - headInputZ;
                    }
                }
                positions[index] = componentTransform.InverseTransformPosition(targetWorld);
            }
            else
            {
                positions[index].Z = runtime.InputTransforms[index].GetTranslation().Z;
            }

            if (waveEnabled)
            {
                // Use a common lateral direction along the head-to-tail path.
                // Each segment's lateral wave belongs to its own contact plane.
                const FVector waveUp = bIsExternalSurfacePath ? cursor.Normal : FVector::UpVector;
                const FVector forward = FVector::VectorPlaneProject(-cursor.Backward, waveUp).GetSafeNormal();
                const FVector lateral = FVector::CrossProduct(waveUp, forward).GetSafeNormal();
                const double fade = FMath::Clamp(waveDistance / fadeDistance, 0.0, 1.0);
                const double envelope = fade * fade * (3.0 - 2.0 * fade);
                const double phase = ExternalWavePhase - 2.0 * PI * waveDistance / waveLength;
                const double displacement = static_cast<double>(ExternalWaveAmplitude) * envelope * FMath::Sin(phase);
                const FVector offsetCS = componentTransform.InverseTransformVector(lateral * displacement);
                if (bFollowHeight)
                {
                    positions[index] += offsetCS;
                }
                else
                {
                    positions[index].X += offsetCS.X;
                    positions[index].Y += offsetCS.Y;
                }

            }
            if (bFollowHeight || waveEnabled)
            {
                const FVector inputPosition = runtime.InputTransforms[index].GetTranslation();
                if (hasPreviousWaveJoint)
                {
                    if (bFollowHeight)
                    {
                        // Project in world space, preserving the incoming 3D chord length.
                        const FVector previousWorld = componentTransform.TransformPosition(previousWavePosition);
                        const FVector targetWorld = componentTransform.TransformPosition(positions[index]);
                        FVector direction = (targetWorld - previousWorld).GetSafeNormal();
                        if (direction.IsNearlyZero()) direction = cursor.Backward.GetSafeNormal();
                        if (direction.IsNearlyZero()) direction = -FVector::ForwardVector;
                        const double length = FVector::Dist(
                            componentTransform.TransformPosition(inputPosition),
                            componentTransform.TransformPosition(previousInputPosition));
                        positions[index] = componentTransform.InverseTransformPosition(previousWorld + direction * length);
                    }
                    else
                    {
                    // Forward length projection: preserve input planar distance and
                    // original height difference, including the branch connector.
                    const FVector inputDelta = inputPosition - previousInputPosition;
                    const double planarLength = FVector(inputDelta.X, inputDelta.Y, 0.0).Size();
                    FVector direction = positions[index] - previousWavePosition;
                    direction.Z = 0.0;
                    if (!direction.Normalize())
                    {
                        direction = componentTransform.InverseTransformVectorNoScale(cursor.Backward);
                        direction.Z = 0.0;
                        if (!direction.Normalize())
                        {
                            direction = FVector::ForwardVector;
                        }
                    }
                    positions[index].X = previousWavePosition.X + direction.X * planarLength;
                    positions[index].Y = previousWavePosition.Y + direction.Y * planarLength;
                    }
                }
                previousWavePosition = positions[index];
                previousInputPosition = inputPosition;
                hasPreviousWaveJoint = true;
            }
#if ENABLE_DRAW_DEBUG
            if (DrawExternalPathDebug)
            {
                ExternalDebugPoints.Add({cursor.Position, FColor::Green, 4.0f});
                if (index == 0)
                {
                    ExternalDebugPoints.Add({cursor.Position, reverse ? FColor::Red : FColor::Blue, 9.0f});
                }
            }
#endif
            FVector worldUp = cursor.Normal;
            if (bSurfaceRotation && index != visualHeadIndex)
            {
                worldUp = GetBlendedExternalSurfaceNormal(cursor.ArcDistanceFromHead, cursor.Normal);
            }
            if (chain.RotationMode == EKMSpineFollowRotationMode::FixedUp)
            {
                KMSpineFollowNormalizeUp(FixedUp, FVector::UpVector, worldUp);
            }
            normals[index] = componentTransform.InverseTransformVectorNoScale(worldUp).GetSafeNormal();

            if (traceStart != INDEX_NONE)
            {
                SegmentTrace.Bones[traceStart + index].Normal = cursor.Normal;
                SegmentTrace.Bones[traceStart + index].PathPosition = cursor.Position;
            }

            if (debugStart != INDEX_NONE)
            {
                FExternalSurfaceDebugSample& sample = ExternalSurfaceDebugSamples[debugStart + index];
                sample.ChainIndex = chainIndex;
                sample.ChainBoneIndex = index;
                sample.MeshBoneIndex = output.Pose.GetPose().GetBoneContainer().MakeMeshPoseIndex(runtime.BoneIndices[index]).GetInt();
                sample.DistanceFromHead = cursor.ArcDistanceFromHead;
                sample.bIsHead = index == visualHeadIndex;
                sample.PathPosition = cursor.Position;
                sample.PathNormal = cursor.Normal;
                sample.PathForward = -cursor.Backward;
                sample.BlendedNormal = worldUp;
            }
        }

        if (bResetExternalLinks == true || runtime.ExternalLinks.Num() != count)
        {
            runtime.ExternalLinks.Reset(count);
            runtime.ExternalLinks.SetNum(count);
            if (traceStart != INDEX_NONE)
            {
                SegmentTrace.bIsLinkReset = true;
            }
        }

        for (int32 step = 0; step < count; ++step)
        {
            const int32 index = reverse == true ? count - 1 - step : step;
            const FVector rawWorld = componentTransform.TransformPosition(positions[index]);
            const FVector inputWorld = worldPosition(runtime.InputTransforms[index]);
            const FVector rawUp = componentTransform.TransformVectorNoScale(normals[index]).GetSafeNormal(
                UE_SMALL_NUMBER, FVector::UpVector);
            FKMSpineFollowLinkRuntime& link = runtime.ExternalLinks[index];
            const FVector previousWorld = link.PreviousWorldPosition;
            const bool bHasPreviousPosition = link.bHasWorldPosition;
            FVector filteredWorld = rawWorld;
            FSegmentTraceBone* trace = traceStart != INDEX_NONE ? &SegmentTrace.Bones[traceStart + index] : nullptr;
            if (trace != nullptr)
            {
                trace->MeshIndex = output.Pose.GetPose().GetBoneContainer().MakeMeshPoseIndex(runtime.BoneIndices[index]).GetInt();
                trace->ChainIndex = chainIndex;
                trace->BoneIndex = index;
                trace->TargetPosition = rawWorld;
                if (index > 0)
                {
                    trace->ExpectedLength = FVector::Dist(worldPosition(runtime.InputTransforms[index]),
                        worldPosition(runtime.InputTransforms[index - 1]));
                }
            }

            if (bHasPreviousBodyJoint == true)
            {
                const double length = FVector::Dist(inputWorld, previousBodyInputWorld);
                if (length > UE_SMALL_NUMBER)
                {
                    const FVector fallback = link.bIsValid == true ? link.WorldFrame.GetAxisX()
                        : (inputWorld - previousBodyInputWorld) / length;
                    FVector direction = (rawWorld - previousRawWorld).GetSafeNormal(UE_SMALL_NUMBER, fallback);
                    if (chain.RotationMode == EKMSpineFollowRotationMode::SurfaceNormal)
                    {
                        const int32 frameIndex = reverse == true ? index : (step > 0 ? index - 1 : INDEX_NONE);
                        const FVector frameUp = reverse == true || frameIndex == INDEX_NONE
                            ? rawUp : previousRawUp;
                        const bool bSurface = bIsExternalSurfacePath == true
                            && (bIsExternalSurfaceHeadActive == true
                                || FVector::DotProduct(rawUp, FVector::UpVector) < 0.9999
                                || FVector::DotProduct(previousRawUp, FVector::UpVector) < 0.9999);
                        const bool bApplyFrame = bSurface == true || link.bWasSurface == true || link.bIsBlending == true;
                        FSegmentTraceBone* frameTrace = traceStart != INDEX_NONE && frameIndex != INDEX_NONE
                            ? &SegmentTrace.Bones[traceStart + frameIndex] : nullptr;
                        const FQuat frame = BlendExternalLinkFrame(link, direction, frameUp,
                            reverse == true ? previousRawUp : rawUp, bSurface,
                            bodySpringDecay, bodySpringStep, frameTrace != nullptr ? &frameTrace->TargetFrame : nullptr);
                        if (frameTrace != nullptr)
                        {
                            frameTrace->FilteredFrame = frame;
                            frameTrace->bHasFrame = true;
                        }
                        direction = frame.GetAxisX();

                        if (bApplyFrame == true && frameIndex != INDEX_NONE && frameIndex != visualHeadIndex)
                        {
                            normals[frameIndex] = componentTransform.InverseTransformVectorNoScale(
                                frame.GetAxisZ()).GetSafeNormal();
                        }
                    }
                    else
                    {
                        link = FKMSpineFollowLinkRuntime();
                    }

                    filteredWorld = previousFilteredWorld + direction * length;
                    if (bHasPreviousPosition == true)
                    {
                        const FVector limitedWorld = LimitExternalJointPosition(previousFilteredWorld, direction,
                            previousWorld, rawUp, length, maxBodyStep);
                        if (bIsSegmentTraceEnabled == true && limitedWorld.Equals(filteredWorld, UE_KINDA_SMALL_NUMBER) == false)
                        {
                            ++SegmentTrace.LimitedBoneCount;
                        }
                        filteredWorld = limitedWorld;
                    }
                }
                else
                {
                    filteredWorld = previousFilteredWorld;
                    link = FKMSpineFollowLinkRuntime();
                }
            }
            else
            {
                link = FKMSpineFollowLinkRuntime();
                if (bHasPreviousPosition == true)
                {
                    maxBodyStep = FMath::Max(maxBodyStep, FVector::Dist(filteredWorld, previousWorld) + correctionStep);
                    if (bIsSegmentTraceEnabled == true)
                    {
                        SegmentTrace.PositionStepLimit = maxBodyStep;
                    }
                }
            }

            link.PreviousWorldPosition = filteredWorld;
            link.bHasWorldPosition = true;
            positions[index] = componentTransform.InverseTransformPosition(filteredWorld);
            previousRawWorld = rawWorld;
            previousFilteredWorld = filteredWorld;
            previousBodyInputWorld = inputWorld;
            previousRawUp = rawUp;
            bHasPreviousBodyJoint = true;
        }

        const float weight = FMath::Clamp(chain.Weight, 0.0f, 1.0f);
        FQuat parentDelta = FQuat::Identity;
        FVector previousTarget = FVector::ZeroVector;
        FVector previousUp = FVector::ZeroVector;
        for (int32 index = 0; index < count; ++index)
        {
            const FTransform& input = runtime.InputTransforms[index];
            FTransform result = input;
            FQuat rotation = input.GetRotation();
            FVector debugSourceUp = FVector::ZeroVector;
            FVector debugSourceForward = FVector::ZeroVector;
            FVector debugTargetUp = FVector::ZeroVector;
            FVector debugTargetForward = FVector::ZeroVector;
            bool bHasDebugTargetFrame = false;

            if (debugStart != INDEX_NONE)
            {
                const int32 neighbor = index + 1 < count ? index + 1 : index - 1;
                const double sign = (reverse == (index + 1 < count)) ? 1.0 : -1.0;
                debugSourceUp = input.GetRotation().RotateVector(runtime.LocalUpDirections[index]).GetSafeNormal();
                debugSourceForward = (runtime.InputTransforms[neighbor].GetTranslation() - input.GetTranslation()).GetSafeNormal() * sign;
                debugTargetUp = normals[index];
                debugTargetForward = (positions[neighbor] - positions[index]).GetSafeNormal() * sign;
            }

            if (index + 1 < count)
            {
                const FVector source = (runtime.InputTransforms[index + 1].GetTranslation() - input.GetTranslation()).GetSafeNormal();
                const FVector target = (positions[index + 1] - positions[index]).GetSafeNormal();
                if (!source.IsNearlyZero() && !target.IsNearlyZero())
                {
                    if (chain.RotationMode == EKMSpineFollowRotationMode::Free3D)
                    {
                        rotation = FQuat::FindBetweenNormals(source, target) * rotation;
                    }
                    else
                    {
                        FVector sourceUp = FVector::VectorPlaneProject(rotation.RotateVector(runtime.LocalUpDirections[index]), source).GetSafeNormal();
                        if (sourceUp.IsNearlyZero())
                        {
                            sourceUp = Perpendicular(source);
                        }
                        FVector targetUp = FVector::VectorPlaneProject(normals[index], target).GetSafeNormal();
                        if (bSurfaceRotation)
                        {
                            const FVector stableUp = previousTarget.IsNearlyZero()
                                ? FVector::ZeroVector
                                : FQuat::FindBetweenNormals(previousTarget, target).RotateVector(previousUp);
                            targetUp = ResolveSurfaceRotationUp(target, normals[index], stableUp, normals[index + 1]);
                            previousTarget = target;
                            previousUp = targetUp;
                        }
                        else if (targetUp.IsNearlyZero())
                        {
                            targetUp = Perpendicular(target);
                        }
                        const FQuat sourceFrame(FRotationMatrix::MakeFromXZ(source, sourceUp));
                        const FQuat targetFrame(FRotationMatrix::MakeFromXZ(target, targetUp));
                        rotation = targetFrame * sourceFrame.Inverse() * rotation;
                        if (debugStart != INDEX_NONE)
                        {
                            const double sign = reverse ? 1.0 : -1.0;
                            debugSourceUp = sourceUp;
                            debugSourceForward = source * sign;
                            debugTargetUp = targetUp;
                            debugTargetForward = target * sign;
                            bHasDebugTargetFrame = true;
                        }
                    }
                }
                rotation.Normalize();
                parentDelta = rotation * input.GetRotation().Inverse();
            }
            else
            {
                // Preserve the incoming terminal joint orientation relative to its parent.
                rotation = (parentDelta * rotation).GetNormalized();
            }

            if (index == visualHeadIndex && chain.RotationMode == EKMSpineFollowRotationMode::SurfaceNormal)
            {
                const bool bHeadSurfaceRotation = bSurfaceRotation && bIsExternalSurfaceHeadActive;
                if (bHeadSurfaceRotation)
                {
                    // Use the head's own committed forward/normal, not the
                    // previous neck joint's delta. Bone axes need not be X/Z.
                    // The source frame comes from the incoming anatomical pose.
                    const int32 neighbor = reverse ? index - 1 : index + 1;
                    const FVector sourceUp = input.GetRotation().RotateVector(runtime.LocalUpDirections[index]).GetSafeNormal();
                    const FVector sourceForward = FVector::VectorPlaneProject(
                        input.GetTranslation() - runtime.InputTransforms[neighbor].GetTranslation(), sourceUp).GetSafeNormal();
                    const FVector targetUp = normals[index].GetSafeNormal();
                    FVector targetForward = FVector::VectorPlaneProject(
                        componentTransform.InverseTransformVectorNoScale(ExternalHeadDirection), targetUp).GetSafeNormal();
                    if (targetForward.IsNearlyZero())
                    {
                        targetForward = FVector::VectorPlaneProject(
                            positions[index] - positions[neighbor], targetUp).GetSafeNormal();
                    }

                    if (sourceForward.IsNearlyZero() == false && sourceUp.IsNearlyZero() == false
                        && targetForward.IsNearlyZero() == false && targetUp.IsNearlyZero() == false)
                    {
                        const FQuat sourceFrame(FRotationMatrix::MakeFromXZ(sourceForward, sourceUp));
                        const FQuat targetFrame(FRotationMatrix::MakeFromXZ(targetForward, targetUp));
                        rotation = (targetFrame * sourceFrame.Inverse() * input.GetRotation()).GetNormalized();
                        if (debugStart != INDEX_NONE)
                        {
                            debugSourceUp = sourceUp;
                            debugSourceForward = sourceForward;
                            debugTargetUp = targetUp;
                            debugTargetForward = targetForward;
                            bHasDebugTargetFrame = true;
                        }
                    }
                }

                // On a return to Walking, blend back to the original terminal
                // pose only until it is reached; a wall in the distant tail must
                // not impose a head turn limit on subsequent ordinary Walking.
                const bool bLimitHeadRotation = bHeadSurfaceRotation
                    || runtime.bWasExternalSurfaceHeadActive || runtime.bIsExternalSurfaceHeadReturnPending;
                const FQuat desiredWorld = (componentTransform.GetRotation() * rotation).GetNormalized();
                const FQuat resultWorld = LimitExternalHeadRotation(runtime, desiredWorld,
                    componentTransform.TransformPosition(positions[index]), deltaTime, bLimitHeadRotation);
                if (traceStart != INDEX_NONE)
                {
                    FSegmentTraceBone& trace = SegmentTrace.Bones[traceStart + index];
                    trace.TargetFrame = desiredWorld;
                    trace.FilteredFrame = resultWorld;
                    trace.bHasFrame = true;
                }
                runtime.bWasExternalSurfaceHeadActive = bHeadSurfaceRotation;
                runtime.bIsExternalSurfaceHeadReturnPending = bHeadSurfaceRotation == false
                    && bLimitHeadRotation && FMath::Abs(resultWorld | desiredWorld) < 0.999999;
                if (bLimitHeadRotation)
                {
                    rotation = (componentTransform.GetRotation().Inverse() * resultWorld).GetNormalized();
                }
            }

            if (weight > UE_SMALL_NUMBER)
            {
                result.SetTranslation(FMath::Lerp(input.GetTranslation(), positions[index], weight));
                result.SetRotation(FQuat::Slerp(input.GetRotation(), rotation, weight).GetNormalized());
                outBoneTransforms.Add(FBoneTransform(runtime.BoneIndices[index], result));
#if ENABLE_DRAW_DEBUG
                if (DrawExternalPathDebug)
                {
                    ExternalDebugPoints.Add({componentTransform.TransformPosition(result.GetTranslation()), FColor::Magenta, 2.0f});
                }
#endif
            }

            if (traceStart != INDEX_NONE)
            {
                FSegmentTraceBone& trace = SegmentTrace.Bones[traceStart + index];
                trace.OutputPosition = worldPosition(result);
                trace.OutputRotation = (componentTransform.GetRotation() * result.GetRotation()).GetNormalized();
            }

            if (debugStart != INDEX_NONE)
            {
                FExternalSurfaceDebugSample& sample = ExternalSurfaceDebugSamples[debugStart + index];
                sample.Weight = weight;
                sample.bIsOutputWritten = weight > UE_SMALL_NUMBER;
                sample.bHasTargetFrame = bHasDebugTargetFrame;
                sample.BonePosition = componentTransform.TransformPosition(result.GetTranslation());
                sample.TargetNormal = componentTransform.TransformVectorNoScale(debugTargetUp).GetSafeNormal();
                sample.TargetForward = componentTransform.TransformVectorNoScale(debugTargetForward).GetSafeNormal();
                sample.LocalUp = runtime.LocalUpDirections[index];
                sample.LocalForward = input.GetRotation().UnrotateVector(debugSourceForward).GetSafeNormal();
                const FVector localFrameUp = input.GetRotation().UnrotateVector(debugSourceUp).GetSafeNormal();
                sample.InputNormal = componentTransform.TransformVectorNoScale(
                    input.GetRotation().RotateVector(sample.LocalUp)).GetSafeNormal();
                sample.InputForward = componentTransform.TransformVectorNoScale(debugSourceForward).GetSafeNormal();
                sample.AppliedNormal = componentTransform.TransformVectorNoScale(
                    result.GetRotation().RotateVector(sample.LocalUp)).GetSafeNormal();
                sample.AppliedFrameNormal = componentTransform.TransformVectorNoScale(
                    result.GetRotation().RotateVector(localFrameUp)).GetSafeNormal();
                sample.AppliedForward = componentTransform.TransformVectorNoScale(
                    result.GetRotation().RotateVector(sample.LocalForward)).GetSafeNormal();
            }
        }
    };

    if (frontIndex != INDEX_NONE)
    {
        // Head is at distance zero. Walk from EndBone to StartBone.
        solveChain(frontIndex, true);
    }
    if (rearIndex != INDEX_NONE)
    {
        if (frontIndex != INDEX_NONE)
        {
            // Keep the separation of the two branch start joints. This is
            // a virtual connector; the shared skeleton parent is not moved.
            advanceCursor(pathDistance(RuntimeChains[frontIndex].InputTransforms[0],
                RuntimeChains[rearIndex].InputTransforms[0]));
        }
        else
        {
            // Rear-only external mode requires its distance behind the head.
            advanceCursor(FMath::Max(0.0, static_cast<double>(Chains[rearIndex].PathOffset)));
        }
        solveChain(rearIndex, false);
    }
}

void FKMAnimNode_SpineFollow::EvaluateSkeletalControl_AnyThread(
    FComponentSpacePoseContext& output,
    TArray<FBoneTransform>& outBoneTransforms)
{
    ExternalDebugPoints.Reset();
    ExternalSurfaceDebugSamples.Reset();
    SegmentTrace.Bones.Reset();

    if (!output.AnimInstanceProxy || RuntimeChains.Num() != Chains.Num())
    {
        return;
    }

    const FTransform componentTransform = output.AnimInstanceProxy->GetComponentTransform();
    const float deltaTime = PendingDeltaTime;
    PendingDeltaTime = 0.0f;

    for (int32 chainIndex = 0; chainIndex < Chains.Num(); ++chainIndex)
    {
        if (Chains[chainIndex].SolverMode != EKMSpineFollowSolverMode::ExternalPathHistory)
        {
            EvaluateChain(Chains[chainIndex], RuntimeChains[chainIndex], output, componentTransform, deltaTime, outBoneTransforms);
        }
    }

    if (EnableExternalWave)
    {
        ExternalWavePhase = FMath::Fmod(
            ExternalWavePhase + 2.0 * PI * FMath::Max(0.0f, ExternalWaveFrequency) * deltaTime,
            2.0 * PI);
    }

    EvaluateExternalChains(output, componentTransform, deltaTime, outBoneTransforms);
    outBoneTransforms.Sort(FCompareBoneTransformIndex());
}

void FKMAnimNode_SpineFollow::GatherDebugData(FNodeDebugData& debugData)
{
    int32 validChains = 0;
    int32 historyPoints = 0;

    for (const FKMSpineFollowChainRuntime& runtime : RuntimeChains)
    {
        if (runtime.BoneIndices.Num() >= 2)
        {
            ++validChains;
            historyPoints += runtime.History.Num() + runtime.HeadHistory.Num();
        }
    }

    FString debugLine = debugData.GetNodeName(this);
    debugLine += FString::Printf(TEXT(" (Chains: %d/%d, History: %d)"), validChains, Chains.Num(), historyPoints + ExternalHistory.Num());
    debugData.AddDebugItem(debugLine);
    ComponentPose.GatherDebugData(debugData);
}
