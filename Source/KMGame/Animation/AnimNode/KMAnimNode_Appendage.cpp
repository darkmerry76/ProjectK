#include "Animation/AnimNode/KMAnimNode_Appendage.h"

#include "Algo/Reverse.h"
#include "Animation/AnimInstance.h"
#include "Animation/AnimInstanceProxy.h"
#include "Components/SkeletalMeshComponent.h"
#include "Engine/World.h"
#include "CollisionQueryParams.h"
#include "CollisionShape.h"
#include "GameFramework/Actor.h"
#include "DrawDebugHelpers.h"

namespace
{
    // Internal response profile.
    constexpr double ScanFrequency = 0.85;
    constexpr double BlendSeconds = 0.16;
    constexpr double FollowResponse = 16.0;
    constexpr double ReleaseResponse = 8.0;
    constexpr double ContactHoldSeconds = 0.10;
    constexpr double PreviousPoseRetention = 0.60;
    constexpr int32 MaxLinkQueryAttempts = 5;
    constexpr int32 MaxRecheckPasses = 2;

    constexpr int32 SolverIterations = 32;
    constexpr int32 FinalDirectionIterations = 4;
    constexpr int32 ContactNeighborLinks = 2;
    constexpr int32 SmoothNeighborLinks = 4;
    constexpr double ContactSkinWorld = 0.15;
    constexpr double PatchLengthMultiplier = 4.0;
    constexpr double MinBendDegrees = 16.0;
    constexpr double ExtraBendDegrees = 8.0;
    constexpr double CurvatureResponse = 0.32;

    double ResponseAlpha(double response, double deltaTime)
    {
        return 1.0 - FMath::Exp(-response * deltaTime);
    }

    FVector BlendDirection(const FVector& from, const FVector& to, double alpha)
    {
        if (from.IsNearlyZero() == true)
        {
            return to;
        }
        if (to.IsNearlyZero() == true)
        {
            return from;
        }
        const FQuat rotation = FQuat::FindBetweenNormals(from, to);
        return FQuat::Slerp(FQuat::Identity, rotation, alpha).RotateVector(from).GetSafeNormal();
    }

    FVector MakePerpendicular(const FVector& direction, const FVector& preferred)
    {
        FVector perpendicular = FVector::VectorPlaneProject(preferred, direction).GetSafeNormal();
        if (perpendicular.IsNearlyZero() == true)
        {
            const FVector axis = FMath::Abs(direction.Z) < 0.9 ? FVector::UpVector : FVector::ForwardVector;
            perpendicular = FVector::VectorPlaneProject(axis, direction).GetSafeNormal();
        }
        return perpendicular;
    }

    FVector SafeDirection(const FVector& offset, const FVector& fallback)
    {
        const FVector direction = offset.GetSafeNormal();
        return direction.IsNearlyZero() == true ? fallback : direction;
    }

    void RecordContact(FKMAppendageContactState& contact, const FHitResult& hit, const FVector& start)
    {
        // For initial overlap, Normal is the depenetration direction.
        const FVector normal = (hit.bStartPenetrating == true ? hit.Normal : hit.ImpactNormal).GetSafeNormal();
        const FVector safeNormal = normal.IsNearlyZero() == true ? hit.Normal.GetSafeNormal() : normal;
        if (safeNormal.IsNearlyZero() == true || safeNormal.ContainsNaN() == true)
        {
            return;
        }

        // For a normal sphere sweep, Hit.Location is the sphere CENTER at
        // contact; ImpactPoint is on the obstacle and must not be used here.
        const FVector point = hit.bStartPenetrating == true ?
            start + safeNormal * FMath::Max(0.0, static_cast<double>(hit.PenetrationDepth)) :
            static_cast<FVector>(hit.Location);
        if (point.ContainsNaN() == true)
        {
            return;
        }
        contact.PointWorld = point + safeNormal * ContactSkinWorld;
        contact.NormalWorld = safeNormal;
        contact.bIsActive = true;
        contact.Weight = 1.0;
        contact.MissSeconds = 0.0;
    }

    void CollectContactPlane(FKMAppendageChainState& state, FKMAppendageContactState& contact,
        int32 linkIndex, const FTransform& meshWorld, bool bCollisionEnabled, double deltaTime)
    {
        if (bCollisionEnabled == true && contact.bIsActive == true)
        {
            // Hard contact: do not wait for a response blend before blocking.
            contact.Weight = 1.0;
            contact.MissSeconds = 0.0;
        }
        else
        {
            contact.MissSeconds += deltaTime;
            if (bCollisionEnabled == false || contact.MissSeconds > ContactHoldSeconds)
            {
                contact.Weight *= FMath::Exp(-ReleaseResponse * deltaTime);
            }
        }

        if (contact.Weight < 0.01 || contact.NormalWorld.IsNearlyZero() == true)
        {
            contact.Weight = 0.0;
            return;
        }

        // Plane covector transform: nCS = S * R^T * nWorld.
        // Unlike a direction transform, this also handles non-uniform scale.
        const FVector normal = (meshWorld.GetRotation().UnrotateVector(contact.NormalWorld) *
            meshWorld.GetScale3D()).GetSafeNormal();
        if (normal.IsNearlyZero() == true || normal.ContainsNaN() == true)
        {
            return;
        }

        FKMAppendageContactPlane& plane = state.ContactPlanes.AddDefaulted_GetRef();
        plane.Point = meshWorld.InverseTransformPosition(contact.PointWorld);
        plane.Normal = normal;
        plane.LinkIndex = linkIndex;
        const double strength = FMath::Clamp(
            contact.Weight * (bCollisionEnabled == true ? 1.0 : state.ControlWeight), 0.0, 1.0);
        // A fading plane must not become effectively hard just because it is
        // evaluated many times within a single solve. Full strength stays hard.
        plane.Weight = 1.0 - FMath::Pow(1.0 - strength,
            1.0 / (SolverIterations + 2 * FinalDirectionIterations));
        const double patchRadius = FMath::Max(state.Lengths[linkIndex] * PatchLengthMultiplier, 2.0);
        plane.PatchRadiusSquared = FMath::Square(patchRadius);

        const int32 first = FMath::Max(0, linkIndex - SmoothNeighborLinks);
        const int32 last = FMath::Min(state.Positions.Num() - 1, linkIndex + 1 + SmoothNeighborLinks);
        for (int32 index = first; index <= last; ++index)
        {
            const int32 distance = FMath::Max(0, FMath::Max(linkIndex - index, index - linkIndex - 1));
            const double falloff = 1.0 - static_cast<double>(distance) / (SmoothNeighborLinks + 1);
            state.ContactInfluences[index] = FMath::Max(state.ContactInfluences[index], strength * falloff);
        }
    }

    bool AffectsPoint(const FKMAppendageContactPlane& plane, int32 pointIndex, const FVector& point)
    {
        if (pointIndex < plane.LinkIndex - ContactNeighborLinks ||
            pointIndex > plane.LinkIndex + 1 + ContactNeighborLinks)
        {
            return false;
        }
        // Do not extend a plane from a small obstacle over the whole chain.
        // The original hit link always uses the plane.
        if (pointIndex == plane.LinkIndex || pointIndex == plane.LinkIndex + 1)
        {
            return true;
        }
        const FVector tangent = FVector::VectorPlaneProject(point - plane.Point, plane.Normal);
        return tangent.SizeSquared() <= plane.PatchRadiusSquared;
    }

    void ProjectContacts(FKMAppendageChainState& state)
    {
        for (const FKMAppendageContactPlane& plane : state.ContactPlanes)
        {
            const int32 first = FMath::Max(1, plane.LinkIndex - ContactNeighborLinks);
            const int32 last = FMath::Min(state.Positions.Num() - 1, plane.LinkIndex + 1 + ContactNeighborLinks);
            // Point zero is the fixed attachment; the mesh/head owns its transform.
            for (int32 index = first; index <= last; ++index)
            {
                FVector& point = state.Positions[index];
                if (AffectsPoint(plane, index, point) == false)
                {
                    continue;
                }
                const double distance = FVector::DotProduct(point - plane.Point, plane.Normal);
                if (distance < 0.0)
                {
                    point -= plane.Normal * (distance * plane.Weight);
                }
            }
        }
    }

    void SolveLength(FKMAppendageChainState& state, int32 linkIndex)
    {
        FVector& start = state.Positions[linkIndex];
        FVector& end = state.Positions[linkIndex + 1];
        const double restLength = state.Lengths[linkIndex];
        if (restLength <= UE_SMALL_NUMBER)
        {
            end = start;
            return;
        }

        const FVector offset = end - start;
        const double length = offset.Size();
        const FVector desired = SafeDirection(state.DesiredPositions[linkIndex + 1] -
            state.DesiredPositions[linkIndex], FVector::ForwardVector);
        const FVector direction = SafeDirection(offset, desired);
        const FVector correction = direction * (length - restLength);

        // Equal inverse mass, except the fixed root (inverse mass zero).
        const double startWeight = linkIndex == 0 ? 0.0 : 0.5;
        start += correction * startWeight;
        end -= correction * (1.0 - startWeight);
    }

    void SolveBend(FKMAppendageChainState& state, int32 jointIndex)
    {
        const double firstLength = state.Lengths[jointIndex - 1];
        const double secondLength = state.Lengths[jointIndex];
        if (firstLength <= UE_SMALL_NUMBER || secondLength <= UE_SMALL_NUMBER)
        {
            return;
        }

        // A maximum turning angle is equivalent to a minimum chord length,
        // provided both adjacent link lengths are constrained.
        const double minChord = FMath::Sqrt(FMath::Max(0.0,
            FMath::Square(firstLength) + FMath::Square(secondLength) +
            2.0 * firstLength * secondLength * state.BendCosines[jointIndex - 1]));
        FVector& first = state.Positions[jointIndex - 1];
        FVector& last = state.Positions[jointIndex + 1];
        const FVector offset = last - first;
        const double chord = offset.Size();
        if (chord >= minChord)
        {
            return;
        }

        const FVector desired = SafeDirection(state.DesiredPositions[jointIndex + 1] -
            state.DesiredPositions[jointIndex - 1], FVector::ForwardVector);
        const FVector direction = SafeDirection(offset, desired);
        const FVector correction = direction * (minChord - chord);
        const double firstWeight = jointIndex == 1 ? 0.0 : 0.5;
        first -= correction * firstWeight;
        last += correction * (1.0 - firstWeight);
    }

    void SmoothCurvature(FKMAppendageChainState& state, int32 jointIndex)
    {
        const double firstLength = state.Lengths[jointIndex - 1];
        const double secondLength = state.Lengths[jointIndex];
        const double total = firstLength + secondLength;
        if (total <= UE_SMALL_NUMBER)
        {
            return;
        }
        const double influence = state.ContactInfluences[jointIndex];
        if (influence <= UE_SMALL_NUMBER)
        {
            return;
        }

        const double alpha = firstLength / total;
        const FVector desiredChord = FMath::Lerp(state.DesiredPositions[jointIndex - 1],
            state.DesiredPositions[jointIndex + 1], alpha);
        // Retain some curvature of the underlying animation/idle scan instead
        // of pulling the entire antenna toward a rigid straight line.
        const FVector desiredCurvature = (state.DesiredPositions[jointIndex] - desiredChord) * 0.75;
        const FVector currentChord = FMath::Lerp(state.Positions[jointIndex - 1],
            state.Positions[jointIndex + 1], alpha);
        state.Positions[jointIndex] = FMath::Lerp(state.Positions[jointIndex],
            currentChord + desiredCurvature, CurvatureResponse * influence);
    }

    FVector ClampDirectionToCone(const FVector& direction, const FVector& axis, double minCos)
    {
        if (axis.IsNearlyZero() == true || FVector::DotProduct(direction, axis) >= minCos)
        {
            return direction;
        }

        const FVector tangent = MakePerpendicular(axis, direction);
        return (axis * minCos + tangent * FMath::Sqrt(FMath::Max(0.0, 1.0 - minCos * minCos))).GetSafeNormal();
    }

    FVector ConstrainDirectionToPlane(const FVector& direction, const FVector& start, double length,
        const FKMAppendageContactPlane& plane)
    {
        const double requiredCos = -FVector::DotProduct(start - plane.Point, plane.Normal) / length;
        if (FVector::DotProduct(direction, plane.Normal) >= requiredCos)
        {
            return direction;
        }
        // If the fixed predecessor is too deeply in an obstacle to reach
        // the plane, move as far outward as the immutable link length allows.
        const double minCos = FMath::Clamp(requiredCos, -1.0, 1.0);
        const FVector corrected = ClampDirectionToCone(direction, plane.Normal, minCos);
        return BlendDirection(direction, corrected, plane.Weight);
    }

    void ProjectChainDirections(FKMAppendageChainState& state, bool bSeedFromFree)
    {
        // Rebuild from the fixed root with exact link lengths. Use the free
        // directions for the seed, and the relaxed positions for the final pass.
        // Both passes recheck local planes on the sphere of reachable endpoints.
        state.Positions[0] = state.DesiredPositions[0];
        FVector previousDirection = FVector::ZeroVector;

        for (int32 linkIndex = 0; linkIndex < state.Lengths.Num(); ++linkIndex)
        {
            const double length = state.Lengths[linkIndex];
            const FVector& start = state.Positions[linkIndex];
            if (length <= UE_SMALL_NUMBER)
            {
                state.Positions[linkIndex + 1] = start;
                continue;
            }

            const FVector fallback = SafeDirection(state.DesiredPositions[linkIndex + 1] -
                state.DesiredPositions[linkIndex], FVector::ForwardVector);
            const FVector seed = state.SeedDirections.IsValidIndex(linkIndex) == true ?
                SafeDirection(state.SeedDirections[linkIndex], fallback) : fallback;
            FVector direction = bSeedFromFree == true ? seed :
                SafeDirection(state.Positions[linkIndex + 1] - start, fallback);
            const bool bLimitBend = linkIndex > 0 && state.Lengths[linkIndex - 1] > UE_SMALL_NUMBER &&
                state.ContactInfluences[linkIndex] > 0.01;

            for (int32 iteration = 0; iteration < FinalDirectionIterations; ++iteration)
            {
                if (bLimitBend == true)
                {
                    direction = ClampDirectionToCone(direction, previousDirection, state.BendCosines[linkIndex - 1]);
                }

                for (const FKMAppendageContactPlane& plane : state.ContactPlanes)
                {
                    const FVector end = start + direction * length;
                    if (AffectsPoint(plane, linkIndex + 1, end) == true)
                    {
                        direction = ConstrainDirectionToPlane(direction, start, length, plane);
                    }
                }
            }

            state.Positions[linkIndex + 1] = start + direction * length;
            previousDirection = direction;
        }
    }

    void SolveContactChain(FKMAppendageChainState& state, bool bUseCurrentSeed = false)
    {
        if (state.ContactPlanes.IsEmpty() == true)
        {
            return; // Preserve V1.01's free motion exactly when not in contact.
        }

        // Seed with length-preserving projected free directions, not positions
        // flattened onto the contact plane (which would compress the chain).
        if (bUseCurrentSeed == false)
        {
            ProjectChainDirections(state, true);
        }

        for (int32 iteration = 0; iteration < SolverIterations; ++iteration)
        {
            // Alternate sweep direction to distribute corrections along the chain.
            const bool bReverse = (iteration & 1) != 0;
            for (int32 index = 1; index < state.Positions.Num() - 1; ++index)
            {
                const int32 jointIndex = bReverse == true ? state.Positions.Num() - 1 - index : index;
                SmoothCurvature(state, jointIndex);
                if (state.ContactInfluences[jointIndex] > 0.01)
                {
                    SolveBend(state, jointIndex);
                }
            }
            for (int32 index = 0; index < state.Lengths.Num(); ++index)
            {
                const int32 linkIndex = bReverse == true ? state.Lengths.Num() - 1 - index : index;
                SolveLength(state, linkIndex);
            }
            ProjectContacts(state);
        }
        ProjectChainDirections(state, false);
    }

    // Scene queries live only on the game thread. This stack object is never
    // retained in the node or passed to a worker.
    struct FAppendageSceneQuery
    {
        const UWorld* World = nullptr;
        FCollisionQueryParams Params;
        FCollisionObjectQueryParams Objects;
        FCollisionShape Shape;
        bool bIsDebug = false;

        FAppendageSceneQuery(const USkeletalMeshComponent& mesh, float radius,
            bool bTraceComplex, bool bDrawDebug)
            : World(mesh.GetWorld())
            , Params(SCENE_QUERY_STAT(KMAppendage), bTraceComplex, mesh.GetOwner())
            , Shape(FCollisionShape::MakeSphere(FMath::Max(0.1f, radius)))
            , bIsDebug(bDrawDebug)
        {
            check(IsInGameThread());
            Params.bFindInitialOverlaps = true;
            Objects.AddObjectTypesToQuery(ECC_WorldStatic);
            Objects.AddObjectTypesToQuery(ECC_WorldDynamic);
            Objects.AddObjectTypesToQuery(ECC_Pawn);
        }

        bool Sweep(const FVector& start, const FVector& end, FHitResult& hit) const
        {
            check(IsInGameThread());
            if (World == nullptr || FVector::DistSquared(start, end) <= UE_SMALL_NUMBER)
            {
                return false;
            }
            const bool bHit = World->SweepSingleByObjectType(
                hit, start, end, FQuat::Identity, Objects, Shape, Params);

#if ENABLE_DRAW_DEBUG
            if (bIsDebug == true)
            {
                DrawDebugLine(World, start, end, bHit == true ? FColor::Red : FColor::Green,
                    false, 0.0f, 0, 0.35f);
                if (bHit == true)
                {
                    const FVector location = static_cast<FVector>(hit.Location);
                    const FVector normal = (hit.bStartPenetrating == true ? hit.Normal : hit.ImpactNormal).GetSafeNormal();
                    DrawDebugSphere(World, location, Shape.GetSphereRadius(), 8, FColor::Red, false, 0.0f, 0, 0.35f);
                    DrawDebugLine(World, location, location + normal * 8.0, FColor::Blue, false, 0.0f, 0, 0.65f);
                }
            }
#endif
            return bHit;
        }
    };

    void ClearActiveContacts(FKMAppendageChainState& state)
    {
        for (FKMAppendageLinkState& link : state.Links)
        {
            link.VisibleContact.bIsActive = false;
            link.DesiredContact.bIsActive = false;
            link.MotionContact.bIsActive = false;
        }
    }

    void BuildContactPlanes(FKMAppendageChainState& state, const FTransform& meshWorld,
        bool bCollisionEnabled, double deltaTime)
    {
        state.ContactPlanes.Reset();
        for (double& influence : state.ContactInfluences)
        {
            influence = 0.0;
        }
        for (int32 linkIndex = 0; linkIndex < state.Links.Num(); ++linkIndex)
        {
            if (state.Lengths[linkIndex] <= UE_SMALL_NUMBER)
            {
                continue;
            }
            FKMAppendageLinkState& link = state.Links[linkIndex];
            CollectContactPlane(state, link.VisibleContact, linkIndex, meshWorld, bCollisionEnabled, deltaTime);
            CollectContactPlane(state, link.DesiredContact, linkIndex, meshWorld, bCollisionEnabled, deltaTime);
            CollectContactPlane(state, link.MotionContact, linkIndex, meshWorld, bCollisionEnabled, deltaTime);
        }
    }

    bool MakeHardPlane(const FKMAppendageContactState& contact, const FTransform& meshWorld,
        FKMAppendageContactPlane& outPlane)
    {
        if (contact.bIsActive == false || contact.NormalWorld.IsNearlyZero() == true)
        {
            return false;
        }
        outPlane.Point = meshWorld.InverseTransformPosition(contact.PointWorld);
        outPlane.Normal = (meshWorld.GetRotation().UnrotateVector(contact.NormalWorld) *
            meshWorld.GetScale3D()).GetSafeNormal();
        outPlane.Weight = 1.0;
        return outPlane.Normal.IsNearlyZero() == false && outPlane.Point.ContainsNaN() == false;
    }

    FVector ProjectStableDirection(const FVector& direction, const FVector& start, double length,
        const FKMAppendageContactPlane& plane, const FVector& preferred)
    {
        const double requiredCos = -FVector::DotProduct(start - plane.Point, plane.Normal) / length;
        if (FVector::DotProduct(direction, plane.Normal) >= requiredCos)
        {
            return direction;
        }

        const double minCos = FMath::Clamp(requiredCos, -1.0, 1.0);
        FVector tangent = FVector::VectorPlaneProject(direction, plane.Normal);
        // A nearly head-on hit has no unique bend direction. Use the last
        // stable direction rather than selecting a different tangent each frame.
        if (tangent.SizeSquared() < 0.04)
        {
            tangent = FVector::VectorPlaneProject(preferred, plane.Normal);
        }
        tangent = MakePerpendicular(plane.Normal, tangent);
        return (plane.Normal * minCos + tangent *
            FMath::Sqrt(FMath::Max(0.0, 1.0 - minCos * minCos))).GetSafeNormal();
    }

    // Sweep a real candidate span. Correct on the sphere of reachable endpoints,
    // then sweep again. Each accepted link has been checked before becoming the
    // predecessor of the next link. Retain all distinct planes from this attempt
    // so a second wall in a corner cannot simply erase the first one.
    bool ResolveCurrentLink(const FAppendageSceneQuery& query, const FTransform& meshWorld,
        const FVector& start, double length, const FVector& preferred,
        FKMAppendageContactState& contact, FVector& direction, bool& bInitialOverlap,
        const FKMAppendageContactState* motionContact = nullptr)
    {
        TArray<FKMAppendageContactPlane, TInlineAllocator<MaxLinkQueryAttempts + 1>> planes;
        if (motionContact != nullptr)
        {
            FKMAppendageContactPlane motionPlane;
            if (MakeHardPlane(*motionContact, meshWorld, motionPlane) == true)
            {
                planes.Add(motionPlane);
                direction = ProjectStableDirection(direction, start, length, motionPlane, preferred);
            }
        }

        const FVector startWorld = meshWorld.TransformPosition(start);
        for (int32 attempt = 0; attempt < MaxLinkQueryAttempts; ++attempt)
        {
            FHitResult hit;
            const FVector endWorld = meshWorld.TransformPosition(start + direction * length);
            if (query.Sweep(startWorld, endWorld, hit) == false)
            {
                return true;
            }

            bInitialOverlap = bInitialOverlap || hit.bStartPenetrating;
            RecordContact(contact, hit, startWorld);

            FKMAppendageContactPlane plane;
            if (MakeHardPlane(contact, meshWorld, plane) == false)
            {
                break;
            }

            bool bDuplicate = false;
            for (FKMAppendageContactPlane& existing : planes)
            {
                if (FVector::DotProduct(existing.Normal, plane.Normal) > 0.995 &&
                    FMath::Abs(FVector::DotProduct(existing.Point - plane.Point, plane.Normal)) < 0.25)
                {
                    existing = plane;
                    bDuplicate = true;
                    break;
                }
            }
            if (bDuplicate == false)
            {
                planes.Add(plane);
            }

            const FVector before = direction;
            for (int32 pass = 0; pass < FinalDirectionIterations; ++pass)
            {
                for (const FKMAppendageContactPlane& candidate : planes)
                {
                    direction = ProjectStableDirection(direction, start, length, candidate, preferred);
                }
            }

            if (FVector::DistSquared(before, direction) < 1.e-8)
            {
                // A grazing sweep or a pinned root inside collision can have
                // no exact solution. Try a small extra outward turn.
                FVector outward = FVector::ZeroVector;
                for (const FKMAppendageContactPlane& candidate : planes)
                {
                    outward += candidate.Normal;
                }
                if (outward.IsNearlyZero() == true)
                {
                    outward = plane.Normal;
                }
                direction = SafeDirection(direction + outward.GetSafeNormal() * 0.35, plane.Normal);
            }
        }

        FHitResult finalHit;
        const bool bStillHit = query.Sweep(startWorld,
            meshWorld.TransformPosition(start + direction * length), finalHit);
        if (bStillHit == true)
        {
            bInitialOverlap = bInitialOverlap || finalHit.bStartPenetrating;
            RecordContact(contact, finalHit, startWorld);
        }
        // Impossible cases stay length preserving and are counted, not hidden.
        return bStillHit == false;
    }

    void CollectMotionContact(const FAppendageSceneQuery& query, const FTransform& meshWorld,
        FKMAppendageChainState& state, int32 linkIndex, const FVector& start,
        const FVector& candidate, double chainLengthWorld)
    {
        if (state.bHasPose == false || state.PreviousWorldPositions.IsValidIndex(linkIndex + 1) == false)
        {
            return;
        }

        const FVector previous = state.PreviousWorldPositions[linkIndex + 1];
        const FVector startWorld = meshWorld.TransformPosition(start);
        const FVector candidateWorld = meshWorld.TransformPosition(candidate);
        const double travel = FVector::Distance(previous, candidateWorld);
        if (travel <= 0.05 || travel > chainLengthWorld)
        {
            return;
        }

        FHitResult hit;
        if (query.Sweep(previous, candidateWorld, hit) == true && hit.bStartPenetrating == false)
        {
            FKMAppendageContactState contact;
            RecordContact(contact, hit, previous);
            // Reject the back-side hit when the current chain root/predecessor
            // has already legitimately travelled around the obstacle.
            if (contact.bIsActive == true &&
                FVector::DotProduct(startWorld - contact.PointWorld, contact.NormalWorld) >= -ContactSkinWorld)
            {
                state.Links[linkIndex].MotionContact = contact;
            }
        }
    }

    void ScanCurrentSeed(const FAppendageSceneQuery& query, const FTransform& meshWorld,
        FKMAppendageChainState& state)
    {
        state.Positions[0] = state.DesiredPositions[0];
        double chainLengthWorld = 0.0;
        for (int32 linkIndex = 0; linkIndex < state.Links.Num(); ++linkIndex)
        {
            chainLengthWorld += meshWorld.TransformVector(state.DesiredPositions[linkIndex + 1] -
                state.DesiredPositions[linkIndex]).Size();
        }

        for (int32 linkIndex = 0; linkIndex < state.Links.Num(); ++linkIndex)
        {
            FKMAppendageLinkState& link = state.Links[linkIndex];
            const FVector start = state.Positions[linkIndex];
            const double length = state.Lengths[linkIndex];
            if (length <= UE_SMALL_NUMBER)
            {
                state.Positions[linkIndex + 1] = start;
                continue;
            }

            const FVector freeDirection = SafeDirection(state.DesiredPositions[linkIndex + 1] -
                state.DesiredPositions[linkIndex], FVector::ForwardVector);
            const FVector preferred = SafeDirection(state.SeedDirections[linkIndex], freeDirection);
            const FVector startWorld = meshWorld.TransformPosition(start);
            if (FVector::DistSquared(freeDirection, preferred) > 1.e-6)
            {
                FHitResult desiredHit;
                if (query.Sweep(startWorld,
                    meshWorld.TransformPosition(start + freeDirection * length), desiredHit) == true)
                {
                    RecordContact(link.DesiredContact, desiredHit, startWorld);
                }
            }

            FVector direction = preferred;
            CollectMotionContact(query, meshWorld, state, linkIndex, start, start + direction * length,
                FMath::Max(1.0, chainLengthWorld));

            bool bInitialOverlap = false;
            ResolveCurrentLink(query, meshWorld, start, length, preferred, link.VisibleContact,
                direction, bInitialOverlap, &link.MotionContact);
            state.Positions[linkIndex + 1] = start + direction * length;
        }
    }

    // Recheck PBD's result against the actual scene. Local plane constraints
    // alone do not prove that the new span misses complex collision.
    bool RefreshSolvedContacts(const FAppendageSceneQuery& query, const FTransform& meshWorld,
        FKMAppendageChainState& state)
    {
        bool bHasHit = false;
        for (int32 linkIndex = 0; linkIndex < state.Links.Num(); ++linkIndex)
        {
            if (state.Lengths[linkIndex] <= UE_SMALL_NUMBER)
            {
                continue;
            }
            const FVector startWorld = meshWorld.TransformPosition(state.Positions[linkIndex]);
            const FVector endWorld = meshWorld.TransformPosition(state.Positions[linkIndex + 1]);
            FHitResult hit;
            if (query.Sweep(startWorld, endWorld, hit) == true)
            {
                RecordContact(state.Links[linkIndex].VisibleContact, hit, startWorld);
                bHasHit = true;
                // Do not gather back-side contact planes from distal links
                // after the first obstructed span.
                break;
            }
        }
        return bHasHit;
    }

    void ValidateAndCorrectCurrentChain(const FAppendageSceneQuery& query, const FTransform& meshWorld,
        FKMAppendageChainState& state)
    {
        state.Positions[0] = state.DesiredPositions[0];
        state.UnresolvedLinks = 0;
        state.InitialOverlapLinks = 0;
        double chainLengthWorld = 0.0;
        for (int32 linkIndex = 0; linkIndex < state.Links.Num(); ++linkIndex)
        {
            chainLengthWorld += meshWorld.TransformVector(state.DesiredPositions[linkIndex + 1] -
                state.DesiredPositions[linkIndex]).Size();
        }

        for (int32 linkIndex = 0; linkIndex < state.Links.Num(); ++linkIndex)
        {
            FKMAppendageLinkState& link = state.Links[linkIndex];
            const FVector start = state.Positions[linkIndex];
            const double length = state.Lengths[linkIndex];
            if (length <= UE_SMALL_NUMBER)
            {
                state.Positions[linkIndex + 1] = start;
                continue;
            }
            const FVector preferred = SafeDirection(state.SeedDirections[linkIndex], FVector::ForwardVector);
            FVector direction = SafeDirection(state.Positions[linkIndex + 1] - start, preferred);
            CollectMotionContact(query, meshWorld, state, linkIndex, start, start + direction * length,
                FMath::Max(1.0, chainLengthWorld));
            bool bInitialOverlap = false;
            const bool bClear = ResolveCurrentLink(query, meshWorld, start, length, preferred,
                link.VisibleContact, direction, bInitialOverlap, &link.MotionContact);
            state.UnresolvedLinks += bClear == false ? 1 : 0;
            state.InitialOverlapLinks += bInitialOverlap == true ? 1 : 0;
            state.Positions[linkIndex + 1] = start + direction * length;
        }
    }

}

FKMAnimNode_Appendage::FKMAnimNode_Appendage()
{
    Chains.SetNum(2);
}

void FKMAnimNode_Appendage::Initialize_AnyThread(const FAnimationInitializeContext& context)
{
    FAnimNode_SkeletalControlBase::Initialize_AnyThread(context);
    PendingDeltaTime = 0.0;
    Phase = 0.0;
    QueryMesh.Reset();
    bIsUsingSameFrameCollision = false;
    for (FKMAppendageChainState& state : RuntimeChains)
    {
        state.bHasPose = false;
        state.ControlWeight = 0.0;
        state.ContactPlanes.Reset();
        state.UnresolvedLinks = 0;
        state.InitialOverlapLinks = 0;
        for (double& influence : state.PreviousContactInfluences)
        {
            influence = 0.0;
        }
        for (FKMAppendageLinkState& link : state.Links)
        {
            link = FKMAppendageLinkState();
        }
    }
}

void FKMAnimNode_Appendage::InitializeBoneReferences(const FBoneContainer& requiredBones)
{
    RuntimeChains.Reset();
    RuntimeChains.SetNum(Chains.Num());
    TSet<int32> usedBones;

    for (int32 chainIndex = 0; chainIndex < Chains.Num(); ++chainIndex)
    {
        FKMAppendageChain& chain = Chains[chainIndex];
        FKMAppendageChainState& state = RuntimeChains[chainIndex];
        chain.StartBone.Initialize(requiredBones);
        chain.EndBone.Initialize(requiredBones);
        if (chain.StartBone.IsValidToEvaluate(requiredBones) == false ||
            chain.EndBone.IsValidToEvaluate(requiredBones) == false)
        {
            continue;
        }

        const FCompactPoseBoneIndex start = chain.StartBone.GetCompactPoseIndex(requiredBones);
        FCompactPoseBoneIndex bone = chain.EndBone.GetCompactPoseIndex(requiredBones);
        while (bone.GetInt() != INDEX_NONE && usedBones.Contains(bone.GetInt()) == false)
        {
            state.Bones.Add(bone);
            if (bone == start)
            {
                break;
            }
            bone = requiredBones.GetParentBoneIndex(bone);
        }

        if (state.Bones.Num() < 2 || state.Bones.Last() != start)
        {
            state.Bones.Reset();
            continue;
        }

        Algo::Reverse(state.Bones);
        for (const FCompactPoseBoneIndex index : state.Bones)
        {
            usedBones.Add(index.GetInt());
        }

        state.Links.SetNum(state.Bones.Num() - 1);
        state.Input.SetNum(state.Bones.Num());
        state.Positions.SetNum(state.Bones.Num());
        state.DesiredPositions.SetNum(state.Bones.Num());
        state.Lengths.SetNum(state.Links.Num());
        state.BendCosines.SetNum(state.Links.Num() - 1);
        state.ContactInfluences.SetNum(state.Bones.Num());
        state.ContactPlanes.Reserve(state.Links.Num() * 3);
        state.ProbeEnds.SetNum(state.Links.Num());
        state.PreviousWorldPositions.SetNum(state.Bones.Num());
        state.PreviousRootLocalDirections.Init(FVector::ZeroVector, state.Links.Num());
        state.SeedDirections.Init(FVector::ZeroVector, state.Links.Num());
        state.PreviousContactInfluences.Init(0.0, state.Links.Num());
    }
}

bool FKMAnimNode_Appendage::IsValidToEvaluate(const USkeleton* skeleton, const FBoneContainer& requiredBones)
{
    for (const FKMAppendageChainState& state : RuntimeChains)
    {
        if (state.Bones.Num() >= 2)
        {
            return true;
        }
    }
    return false;
}

void FKMAnimNode_Appendage::UpdateInternal(const FAnimationUpdateContext& context)
{
    FAnimNode_SkeletalControlBase::UpdateInternal(context);
    PendingDeltaTime = FMath::Min(0.1, PendingDeltaTime + FMath::Max(0.0, static_cast<double>(context.GetDeltaTime())));
}

bool FKMAnimNode_Appendage::HasPreUpdate() const
{
    return true;
}

void FKMAnimNode_Appendage::PreUpdate(const UAnimInstance* animInstance)
{
    FAnimNode_SkeletalControlBase::PreUpdate(animInstance);

    for (FKMAppendageChainState& state : RuntimeChains)
    {
        ClearActiveContacts(state);
    }

    USkeletalMeshComponent* mesh = animInstance != nullptr ? animInstance->GetSkelMeshComponent() : nullptr;
    QueryMesh = mesh;
    if (mesh == nullptr || mesh->GetWorld() == nullptr)
    {
        return;
    }

    // Avoid duplicate sampling when the previous evaluation used the direct
    // game-thread path. A change to parallel evaluation may have one cache miss.
    if (bIsSameFrameCollisionEnabled == true && bIsUsingSameFrameCollision == true)
    {
        return;
    }

    const FTransform meshWorld = mesh->GetComponentTransform();
    const FAppendageSceneQuery query(*mesh, CollisionRadius, bIsTraceComplex, bIsDrawCollisionDebug);

    for (FKMAppendageChainState& state : RuntimeChains)
    {
        if (state.bHasPose == false || state.ControlWeight <= UE_SMALL_NUMBER)
        {
            continue;
        }

        for (int32 linkIndex = 0; linkIndex < state.Links.Num(); ++linkIndex)
        {
            FKMAppendageLinkState& link = state.Links[linkIndex];
            const FVector start = meshWorld.TransformPosition(state.Positions[linkIndex]);
            const FVector end = meshWorld.TransformPosition(state.Positions[linkIndex + 1]);
            const FVector probeEnd = meshWorld.TransformPosition(state.ProbeEnds[linkIndex]);
            if (FVector::DistSquared(start, end) <= UE_SMALL_NUMBER)
            {
                continue;
            }

            FHitResult visibleHit;
            if (query.Sweep(start, end, visibleHit) == true)
            {
                RecordContact(link.VisibleContact, visibleHit, start);
            }

            if (FVector::DistSquared(end, probeEnd) > FMath::Square(0.05))
            {
                FHitResult desiredHit;
                if (query.Sweep(start, probeEnd, desiredHit) == true)
                {
                    RecordContact(link.DesiredContact, desiredHit, start);
                }
            }
        }
    }
}

void FKMAnimNode_Appendage::EvaluateChain(FKMAppendageChainState& state, int32 chainIndex,
    FComponentSpacePoseContext& output, const FTransform& meshWorld,
    double deltaTime, const USkeletalMeshComponent* sameFrameMesh,
    TArray<FBoneTransform>& outBoneTransforms)
{
    const int32 count = state.Bones.Num();
    if (count < 2)
    {
        return;
    }

    for (int32 index = 0; index < count; ++index)
    {
        state.Input[index] = output.Pose.GetComponentSpaceTransform(state.Bones[index]);
        state.ContactInfluences[index] = 0.0;
    }
    state.ContactPlanes.Reset();

    const bool bProcedural = Mode != EKMAppendageMode::Animation;
    state.ControlWeight = FMath::Clamp(
        state.ControlWeight + (bProcedural == true ? deltaTime : -deltaTime) / BlendSeconds, 0.0, 1.0);

    const FVector anchor = state.Input[0].GetLocation();
    const FQuat rootRotation = state.Input[0].GetRotation();
    FVector forward = (state.Input.Last().GetLocation() - anchor).GetSafeNormal();
    if (forward.IsNearlyZero() == true)
    {
        forward = rootRotation.GetAxisX();
    }
    const FVector up = MakePerpendicular(forward, rootRotation.GetAxisZ());
    const FVector side = FVector::CrossProduct(up, forward).GetSafeNormal();

    FQuat aim = FQuat::Identity;
    if (Mode == EKMAppendageMode::Target && TargetWorldLocation.ContainsNaN() == false)
    {
        const FVector target = (meshWorld.InverseTransformPosition(TargetWorldLocation) - anchor).GetSafeNormal();
        if (target.IsNearlyZero() == false)
        {
            aim = FQuat::FindBetweenNormals(forward, target);
        }
    }

    const double phase = Phase + chainIndex * PI * 0.75;
    const bool bPassThrough = bProcedural == false && state.ControlWeight <= UE_SMALL_NUMBER;
    state.DesiredPositions[0] = anchor;

    // First compute the unconstrained free-motion pose. Contact never changes
    // DirectionWorld, so neighboring links do not acquire unrelated inertia.
    for (int32 linkIndex = 0; linkIndex < state.Links.Num(); ++linkIndex)
    {
        FKMAppendageLinkState& link = state.Links[linkIndex];
        const FVector offset = state.Input[linkIndex + 1].GetLocation() - state.Input[linkIndex].GetLocation();
        const double length = offset.Size();
        const FVector direction = offset.GetSafeNormal();
        const FVector inputWorld = meshWorld.TransformVectorNoScale(direction).GetSafeNormal();
        const double fraction = static_cast<double>(linkIndex + 1) / state.Links.Num();
        state.Lengths[linkIndex] = length;

        if (bPassThrough == true || length <= UE_SMALL_NUMBER)
        {
            link = FKMAppendageLinkState();
            link.DirectionWorld = inputWorld;
            state.DesiredPositions[linkIndex + 1] = state.DesiredPositions[linkIndex] + offset;
            continue;
        }

        FVector desired = direction;
        if (Mode == EKMAppendageMode::Procedural)
        {
            const double localPhase = phase - fraction * 0.9;
            const double amplitude = 0.35 + fraction * 0.65;
            const double yaw = FMath::DegreesToRadians(24.0) * amplitude * FMath::Sin(localPhase);
            const double pitch = FMath::DegreesToRadians(13.0) * amplitude * FMath::Sin(phase + 1.1 - fraction * 0.7);
            desired = (FQuat(up, yaw) * FQuat(side, pitch)).RotateVector(direction);
        }
        else if (Mode == EKMAppendageMode::Target)
        {
            desired = aim.RotateVector(direction);
        }

        const FVector desiredWorld = meshWorld.TransformVectorNoScale(desired).GetSafeNormal();
        if (state.bHasPose == false || link.DirectionWorld.IsNearlyZero() == true)
        {
            link.DirectionWorld = inputWorld;
        }
        const double response = FMath::Lerp(FollowResponse, FollowResponse * 0.5, fraction);
        link.DirectionWorld = BlendDirection(link.DirectionWorld, desiredWorld, ResponseAlpha(response, deltaTime));

        const FVector solvedDirection = meshWorld.InverseTransformVectorNoScale(link.DirectionWorld).GetSafeNormal();
        const FVector blended = BlendDirection(direction, solvedDirection, state.ControlWeight);
        state.DesiredPositions[linkIndex + 1] = state.DesiredPositions[linkIndex] + blended * length;
    }

    state.Positions = state.DesiredPositions;

    // Re-express the previous corrected shape in the current attachment frame,
    // so translation/rotation of the head does not reset the contact pose.
    for (int32 linkIndex = 0; linkIndex < state.Links.Num(); ++linkIndex)
    {
        const FVector freeDirection = SafeDirection(state.DesiredPositions[linkIndex + 1] -
            state.DesiredPositions[linkIndex], FVector::ForwardVector);
        const double retain = state.bHasPose == true ?
            PreviousPoseRetention * state.PreviousContactInfluences[linkIndex] * state.ControlWeight : 0.0;
        if (retain > UE_SMALL_NUMBER)
        {
            const FVector previousDirection = rootRotation.RotateVector(state.PreviousRootLocalDirections[linkIndex]);
            state.SeedDirections[linkIndex] = BlendDirection(freeDirection, previousDirection, retain);
        }
        else
        {
            state.SeedDirections[linkIndex] = freeDirection;
        }
    }

    state.UnresolvedLinks = 0;
    state.InitialOverlapLinks = 0;

    if (bPassThrough == false)
    {
        for (int32 jointIndex = 1; jointIndex < count - 1; ++jointIndex)
        {
            const FVector before = (state.DesiredPositions[jointIndex] - state.DesiredPositions[jointIndex - 1]).GetSafeNormal();
            const FVector after = (state.DesiredPositions[jointIndex + 1] - state.DesiredPositions[jointIndex]).GetSafeNormal();
            const double cosine = FMath::Clamp(FVector::DotProduct(before, after), -1.0, 1.0);
            const double freeAngle = FMath::RadiansToDegrees(FMath::Acos(cosine));
            const double limit = FMath::Clamp(FMath::Max(MinBendDegrees, freeAngle + ExtraBendDegrees),
                MinBendDegrees, 179.0);
            state.BendCosines[jointIndex - 1] = FMath::Cos(FMath::DegreesToRadians(limit));
        }

        if (sameFrameMesh != nullptr && bProcedural == true)
        {
            // Evaluate is now on the game thread and the incoming Pose already
            // contains SpineFollow's current-frame head transform.
            const FAppendageSceneQuery query(*sameFrameMesh, CollisionRadius, bIsTraceComplex, bIsDrawCollisionDebug);
            ClearActiveContacts(state);
            ScanCurrentSeed(query, meshWorld, state);
            BuildContactPlanes(state, meshWorld, true, deltaTime);
            if (state.ContactPlanes.IsEmpty() == false)
            {
                SolveContactChain(state, true);
                for (int32 pass = 0; pass < MaxRecheckPasses; ++pass)
                {
                    if (RefreshSolvedContacts(query, meshWorld, state) == false)
                    {
                        break;
                    }
                    // Refresh only; do not age the hysteresis multiple times.
                    BuildContactPlanes(state, meshWorld, true, 0.0);
                    SolveContactChain(state, true);
                }
            }
            else
            {
                state.Positions = state.DesiredPositions;
            }

            // Collision has priority over the bend limit if the two conflict;
            // every final span is actually swept on the current pose.
            ValidateAndCorrectCurrentChain(query, meshWorld, state);
            BuildContactPlanes(state, meshWorld, true, 0.0);
#if ENABLE_DRAW_DEBUG
            if (bIsDrawCollisionDebug == true && query.World != nullptr)
            {
                const FVector labelPosition = meshWorld.TransformPosition(state.Positions[0]);
                const FString label = FString::Printf(TEXT("Appendage %d GT: unresolved=%d overlap=%d"),
                    chainIndex, state.UnresolvedLinks, state.InitialOverlapLinks);
                DrawDebugString(query.World, labelPosition, label, nullptr,
                    state.UnresolvedLinks > 0 ? FColor::Red : FColor::Green, 0.0f, false);
            }
#endif
        }
        else
        {
            BuildContactPlanes(state, meshWorld, bProcedural, deltaTime);
            SolveContactChain(state);
        }

    }

    // Emit coherent component-space positions and rotations. The free-motion
    // probe starts at the corrected predecessor and points in the free direction.
    FQuat lastDelta = FQuat::Identity;
    for (int32 linkIndex = 0; linkIndex < state.Links.Num(); ++linkIndex)
    {
        const FVector freeOffset = state.DesiredPositions[linkIndex + 1] - state.DesiredPositions[linkIndex];
        state.ProbeEnds[linkIndex] = state.Positions[linkIndex] + freeOffset;

        if (bPassThrough == true)
        {
            continue;
        }

        const FVector inputDirection = (state.Input[linkIndex + 1].GetLocation() -
            state.Input[linkIndex].GetLocation()).GetSafeNormal();
        const FVector solvedDirection = (state.Positions[linkIndex + 1] - state.Positions[linkIndex]).GetSafeNormal();
        if (inputDirection.IsNearlyZero() == false && solvedDirection.IsNearlyZero() == false)
        {
            lastDelta = FQuat::FindBetweenNormals(inputDirection, solvedDirection);
        }

        FTransform transform = state.Input[linkIndex];
        transform.SetLocation(state.Positions[linkIndex]);
        transform.SetRotation((lastDelta * transform.GetRotation()).GetNormalized());
        outBoneTransforms.Emplace(state.Bones[linkIndex], transform);
    }

    if (bPassThrough == false)
    {
        FTransform tip = state.Input.Last();
        tip.SetLocation(state.Positions.Last());
        tip.SetRotation((lastDelta * tip.GetRotation()).GetNormalized());
        outBoneTransforms.Emplace(state.Bones.Last(), tip);
    }
    for (int32 index = 0; index < count; ++index)
    {
        state.PreviousWorldPositions[index] = meshWorld.TransformPosition(state.Positions[index]);
    }
    for (int32 linkIndex = 0; linkIndex < state.Links.Num(); ++linkIndex)
    {
        const FVector direction = (state.Positions[linkIndex + 1] - state.Positions[linkIndex]).GetSafeNormal();
        state.PreviousRootLocalDirections[linkIndex] = rootRotation.UnrotateVector(direction);
        state.PreviousContactInfluences[linkIndex] = FMath::Max(
            state.ContactInfluences[linkIndex], state.ContactInfluences[linkIndex + 1]);
    }
    state.bHasPose = true;
}

void FKMAnimNode_Appendage::EvaluateSkeletalControl_AnyThread(
    FComponentSpacePoseContext& output, TArray<FBoneTransform>& outBoneTransforms)
{
    const double deltaTime = PendingDeltaTime;
    PendingDeltaTime = 0.0;
    Phase = FMath::Fmod(Phase + 2.0 * PI * ScanFrequency * deltaTime, 2.0 * PI);
    if (output.AnimInstanceProxy == nullptr)
    {
        return;
    }
    const FTransform meshWorld = output.AnimInstanceProxy->GetComponentTransform();

    // Never dereference the UObject weak pointer from worker evaluation.
    const USkeletalMeshComponent* sameFrameMesh = nullptr;
    if (bIsSameFrameCollisionEnabled == true && IsInGameThread() == true)
    {
        const USkeletalMeshComponent* mesh = QueryMesh.Get();
        if (mesh != nullptr && mesh->GetWorld() != nullptr)
        {
            sameFrameMesh = mesh;
        }
    }
    const bool bUseSameFrame = sameFrameMesh != nullptr;
    if (bUseSameFrame == true && bIsUsingSameFrameCollision == false)
    {
        // Old cached plane locations were sampled from a different pose.
        for (FKMAppendageChainState& state : RuntimeChains)
        {
            for (FKMAppendageLinkState& link : state.Links)
            {
                link.VisibleContact = FKMAppendageContactState();
                link.DesiredContact = FKMAppendageContactState();
                link.MotionContact = FKMAppendageContactState();
            }
        }
    }
    bIsUsingSameFrameCollision = bUseSameFrame;

    for (int32 chainIndex = 0; chainIndex < RuntimeChains.Num(); ++chainIndex)
    {
        EvaluateChain(RuntimeChains[chainIndex], chainIndex, output, meshWorld, deltaTime, sameFrameMesh, outBoneTransforms);
    }
    outBoneTransforms.Sort(FCompareBoneTransformIndex());
}

void FKMAnimNode_Appendage::GatherDebugData(FNodeDebugData& debugData)
{
    FString line = debugData.GetNodeName(this);
    int32 validChains = 0;
    int32 contacts = 0;
    int32 unresolved = 0;
    int32 initialOverlaps = 0;
    for (const FKMAppendageChainState& state : RuntimeChains)
    {
        validChains += state.Bones.Num() >= 2 ? 1 : 0;
        unresolved += state.UnresolvedLinks;
        initialOverlaps += state.InitialOverlapLinks;
        for (const FKMAppendageLinkState& link : state.Links)
        {
            contacts += link.VisibleContact.Weight > 0.5 || link.DesiredContact.Weight > 0.5 ||
                link.MotionContact.Weight > 0.5 ? 1 : 0;
        }
    }
    line += FString::Printf(TEXT(" (V1.03 Query=%s, Chains=%d, ContactLinks=%d, Unresolved=%d, InitialOverlap=%d)"),
        bIsUsingSameFrameCollision == true ? TEXT("SameFrameGT") : TEXT("Cached"),
        validChains, contacts, unresolved, initialOverlaps);
    debugData.AddDebugItem(line);
    ComponentPose.GatherDebugData(debugData);
}
