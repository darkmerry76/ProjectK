#include "KMAnimNode_SpineFollow.h"

#include "Algo/Reverse.h"
#include "Animation/AnimInstanceProxy.h"
#include "Math/RotationMatrix.h"
#include "Animation/AnimInstance.h"
#include "Components/SkeletalMeshComponent.h"
#include "GameFramework/Actor.h"
#include "Component/KMSegmentMoverComponent.h"
#include "DrawDebugHelpers.h"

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

void FKMAnimNode_SpineFollow::PreUpdate(const UAnimInstance* animInstance)
{
    FAnimNode_SkeletalControlBase::PreUpdate(animInstance);
    ExternalHistory.Reset();

    const USkeletalMeshComponent* mesh = animInstance ? animInstance->GetSkelMeshComponent() : nullptr;
    const AActor* owner = mesh ? mesh->GetOwner() : nullptr;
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
    const TArray<FKMSegmentPathPoint> history = mover->GetHeadPathHistory();
    KMSpineFollowNormalizeUp(mover->GetHeadWorldDirection(), FVector::ForwardVector, ExternalHeadDirection);
    ExternalHistory.Reserve(history.Num());
    for (const FKMSegmentPathPoint& point : history)
    {
        if (point.Position.ContainsNaN())
        {
            ExternalHistory.Reset();
            return;
        }
        FVector normal;
        KMSpineFollowNormalizeUp(point.Normal, FVector::UpVector, normal);
        ExternalHistory.Add({point.Position, normal, FVector::ZeroVector});
    }
}

// Walk backwards along the world polyline. Intersect each segment with
// a sphere centered at the last joint, so chord length (not arc length)
// matches the actual bone length even on curved paths.
struct FKMAnimNode_SpineFollow::FExternalPathCursor
{
    const FKMAnimNode_SpineFollow& Node;
    const TArray<FKMSpineFollowPathPoint>& Points;
    int32 OlderIndex;
    FVector Position;
    FVector Normal;
    FVector Backward;

    FExternalPathCursor(const FKMAnimNode_SpineFollow& node, const TArray<FKMSpineFollowPathPoint>& points, const FVector& forward)
        : Node(node), Points(points), OlderIndex(points.Num() - 2),
          Position(points.Last().Position), Normal(points.Last().Normal),
          Backward(-forward.GetSafeNormal())
    {
    }

    void Advance(double length)
    {
        if (length <= UE_SMALL_NUMBER)
        {
            return;
        }

        const FVector origin = Position;
        const double radiusSquared = length * length;
        while (OlderIndex >= 0)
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
            const FVector offset = Position - origin;
            if ((older.Position - origin).SizeSquared() >= radiusSquared)
            {
                const double b = FVector::DotProduct(offset, Backward);
                const double discriminant = b * b + radiusSquared - offset.SizeSquared();
                const double step = FMath::Clamp(-b + FMath::Sqrt(FMath::Max(0.0, discriminant)), 0.0, segmentLength);
                Normal = Node.InterpolateNormal(Normal, older.Normal, Backward, step / segmentLength);
                Position += Backward * step;
                return;
            }

            Position = older.Position;
            Normal = older.Normal;
            --OlderIndex;
        }

        // The initial mover history may not yet cover the tail. Extend
        // the oldest tangent without moving or rewriting stored points.
        if (Backward.IsNearlyZero())
        {
            Backward = -FVector::ForwardVector;
        }
        const FVector offset = Position - origin;
        const double b = FVector::DotProduct(offset, Backward);
        const double step = -b + FMath::Sqrt(FMath::Max(0.0, b * b + radiusSquared - offset.SizeSquared()));
        Position += Backward * FMath::Max(0.0, step);
    }
};

void FKMAnimNode_SpineFollow::EvaluateExternalChains(
    FComponentSpacePoseContext& output,
    const FTransform& componentTransform,
    TArray<FBoneTransform>& outBoneTransforms)
{
    if (ExternalHistory.IsEmpty())
    {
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
            continue;
        }
        int32& selectedIndex = chain.FollowAhead ? frontIndex : rearIndex;
        if (selectedIndex != INDEX_NONE)
        {
            // Ambiguous mapping: do not emit a partially connected pose.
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

    FExternalPathCursor cursor(*this, ExternalHistory, ExternalHeadDirection);
    auto worldPosition = [&componentTransform](const FTransform& transform)
    {
        return componentTransform.TransformPosition(transform.GetTranslation());
    };

    // One continuous head-to-tail wave, including the virtual branch connector.
    const bool waveEnabled = EnableExternalWave && ExternalWaveAmplitude > UE_SMALL_NUMBER;
    const double waveLength = FMath::Max(1.0, static_cast<double>(ExternalWaveLength));
    const double fadeDistance = FMath::Max(1.0, static_cast<double>(ExternalWaveHeadFadeDistance));
    const FTransform& headInput = frontIndex != INDEX_NONE
        ? RuntimeChains[frontIndex].InputTransforms.Last()
        : RuntimeChains[rearIndex].InputTransforms[0];
    const double headInputZ = worldPosition(headInput).Z;
    double waveDistance = 0.0;
    bool hasPreviousWaveJoint = false;
    FVector previousWavePosition = FVector::ZeroVector;
    FVector previousInputPosition = FVector::ZeroVector;

    auto pathDistance = [&](const FTransform& a, const FTransform& b)
    {
        const FVector delta = worldPosition(a) - worldPosition(b);
        return FollowExternalPathHeight && PreserveExternalPoseHeightProfile
            ? FVector(delta.X, delta.Y, 0.0).Size() : delta.Size();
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
        TArray<FVector> positions;
        TArray<FVector> normals;
        positions.SetNum(count);
        normals.SetNum(count);

        for (int32 step = 0; step < count; ++step)
        {
            const int32 index = reverse ? count - 1 - step : step;
            if (step > 0)
            {
                const int32 previous = reverse ? index + 1 : index - 1;
                advanceCursor(pathDistance(runtime.InputTransforms[index], runtime.InputTransforms[previous]));
            }
            positions[index] = componentTransform.InverseTransformPosition(cursor.Position);

            if (FollowExternalPathHeight)
            {
                FVector targetWorld = cursor.Position;
                if (PreserveExternalPoseHeightProfile)
                {
                    targetWorld.Z += worldPosition(runtime.InputTransforms[index]).Z - headInputZ;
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
                // Keep lateral wave horizontal in world space.
                const FVector forward = FVector::VectorPlaneProject(-cursor.Backward, FVector::UpVector).GetSafeNormal();
                const FVector lateral = FVector::CrossProduct(FVector::UpVector, forward).GetSafeNormal();
                const double fade = FMath::Clamp(waveDistance / fadeDistance, 0.0, 1.0);
                const double envelope = fade * fade * (3.0 - 2.0 * fade);
                const double phase = ExternalWavePhase - 2.0 * PI * waveDistance / waveLength;
                const double displacement = static_cast<double>(ExternalWaveAmplitude) * envelope * FMath::Sin(phase);
                const FVector offsetCS = componentTransform.InverseTransformVector(lateral * displacement);
                if (FollowExternalPathHeight)
                {
                    positions[index] += offsetCS;
                }
                else
                {
                    positions[index].X += offsetCS.X;
                    positions[index].Y += offsetCS.Y;
                }

            }
            if (FollowExternalPathHeight || waveEnabled)
            {
                const FVector inputPosition = runtime.InputTransforms[index].GetTranslation();
                if (hasPreviousWaveJoint)
                {
                    if (FollowExternalPathHeight)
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
            if (chain.RotationMode == EKMSpineFollowRotationMode::FixedUp)
            {
                KMSpineFollowNormalizeUp(FixedUp, FVector::UpVector, worldUp);
            }
            normals[index] = componentTransform.InverseTransformVectorNoScale(worldUp).GetSafeNormal();
        }

        const float weight = FMath::Clamp(chain.Weight, 0.0f, 1.0f);
        FQuat parentDelta = FQuat::Identity;
        for (int32 index = 0; index < count; ++index)
        {
            const FTransform& input = runtime.InputTransforms[index];
            FTransform result = input;
            FQuat rotation = input.GetRotation();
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
                        if (targetUp.IsNearlyZero())
                        {
                            targetUp = Perpendicular(target);
                        }
                        const FQuat sourceFrame(FRotationMatrix::MakeFromXZ(source, sourceUp));
                        const FQuat targetFrame(FRotationMatrix::MakeFromXZ(target, targetUp));
                        rotation = targetFrame * sourceFrame.Inverse() * rotation;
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

    EvaluateExternalChains(output, componentTransform, outBoneTransforms);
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
