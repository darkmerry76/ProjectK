#include "Animation/AnimNode/KMAnimNode_Appendage.h"

#include "Algo/Reverse.h"
#include "Animation/AnimInstance.h"
#include "Animation/AnimInstanceProxy.h"
#include "Components/SkeletalMeshComponent.h"
#include "Engine/World.h"
#include "CollisionQueryParams.h"
#include "CollisionShape.h"
#include "GameFramework/Actor.h"
#include "Component/KMSegmentMoverComponent.h"
#include "DrawDebugHelpers.h"
#include "CoreGlobals.h"
#include "HAL/PlatformTime.h"
#include "Components/PrimitiveComponent.h"

DEFINE_LOG_CATEGORY_STATIC(LogKMAppendage, Log, All);

namespace
{
    // Internal response profile.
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
    constexpr int32 HardForwardNeighborLinks = 6;
    constexpr int32 SmoothNeighborLinks = 4;
    constexpr double ContactSkinWorld = 0.15;
    constexpr double SideLockSeconds = 0.25;
    constexpr int32 SideNeighborLinks = 3;
    constexpr double MaxCacheLeadWorld = 25.0;
    constexpr int32 MaxSideLocks = 64;
    constexpr double PatchLengthMultiplier = 4.0;
    constexpr double MinBendDegrees = 16.0;
    constexpr double ExtraBendDegrees = 8.0;
    constexpr double CurvatureResponse = 0.32;
    constexpr int32 CurvatureRepairLinks = 4;
    constexpr double CurvaturePreferredDegrees = 10.0;
    constexpr double CurvatureTriggerDegrees = 12.0;
    constexpr double SupportReleaseResponse = 10.0;
    constexpr int32 TransitionDampingLinks = 4;
    constexpr double TransitionDeadZoneWorld = 0.08;
    constexpr double TransitionMaxHistoryFrameSeconds = 0.10;
    constexpr double SupportNormalReversalCm = 0.50;
    constexpr double EventDirectionDegrees = 12.0;
    constexpr double EventJointDeltaDegrees = 6.0;
    constexpr double EventBendDegrees = 20.0;
    constexpr double EventBendOverflowDegrees = 2.0;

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

    // Shared procedural response; MotionState selects range and playback speed.
    struct FAppendageMotionProfile
    {
        double MovementBoost = 0.85;
        double RootHeadResponse = 8.5;
        double TipHeadResponse = 4.2;
        double RootMotionResponse = 32.0;
        double TipMotionResponse = 24.0;
        double WaveScale = 1.0;
        double FrequencyScale = 1.0;
    };

    struct FAppendageExplorationFrame
    {
        FVector Forward = FVector::ForwardVector;
        FVector Outward = FVector(0.0, 1.0, 0.0);
        FVector Up = FVector::UpVector;
    };

    constexpr int32 RelaxCurveSegments = 24;
    constexpr double RelaxMaxReach = 0.975;
    constexpr double RelaxMotionRangeScale = 1.5;
    constexpr double RunMotionRangeScale = 2.0;
    constexpr double BerserkerMotionRangeScale = 2.5;
    constexpr double MaxProbeLateral = 0.80; // Needed for the 2.5x outward sweep.

    double GetMotionRangeScale(EKMAppendageMotionState motionState)
    {
        switch (motionState)
        {
        case EKMAppendageMotionState::Run:
            return RunMotionRangeScale;
        case EKMAppendageMotionState::Berserker:
            return BerserkerMotionRangeScale;
        default:
            return RelaxMotionRangeScale;
        }
    }

    double GetMotionSpeedScale(EKMAppendageMotionState motionState)
    {
        switch (motionState)
        {
        case EKMAppendageMotionState::Run:
            return 1.5;
        case EKMAppendageMotionState::Berserker:
            return 2.0;
        default:
            return 1.0;
        }
    }

    struct FAppendageRelaxCurve
    {
        FVector Points[RelaxCurveSegments + 1];
        double ArcLengths[RelaxCurveSegments + 1];
    };

    FVector RelaxFrameVector(const FAppendageExplorationFrame& frame, const FVector& local)
    {
        return frame.Forward * local.X + frame.Outward * local.Y + frame.Up * local.Z;
    }

    FVector RelaxFrameCoordinates(const FAppendageExplorationFrame& frame, const FVector& offset)
    {
        return FVector(FVector::DotProduct(offset, frame.Forward),
            FVector::DotProduct(offset, frame.Outward), FVector::DotProduct(offset, frame.Up));
    }

    FTransform GetReferenceComponentTransform(FCompactPoseBoneIndex bone,
        const FBoneContainer& requiredBones)
    {
        FTransform result = requiredBones.GetRefPoseTransform(bone);
        bone = requiredBones.GetParentBoneIndex(bone);
        while (bone.GetInt() != INDEX_NONE)
        {
            result = result * requiredBones.GetRefPoseTransform(bone);
            bone = requiredBones.GetParentBoneIndex(bone);
        }
        return result;
    }

    // The positive vertical direction is the surface normal, never a mirrored
    // antenna axis. Both chains have the same forward and up, with opposite sides.
    FAppendageExplorationFrame MakeRelaxFrame(const FVector& forwardHint, const FVector& upHint,
        const FVector& outwardHint, const FVector& fallbackForward, const FVector& fallbackOutward,
        int32 chainIndex)
    {
        FAppendageExplorationFrame frame;
        frame.Up = SafeDirection(upHint, FVector::UpVector);
        const FVector forward = FVector::VectorPlaneProject(forwardHint, frame.Up).GetSafeNormal();
        frame.Forward = SafeDirection(forward, MakePerpendicular(frame.Up, fallbackForward));
        const FVector right = FVector::CrossProduct(frame.Up, frame.Forward).GetSafeNormal();
        double side = FVector::DotProduct(outwardHint.GetSafeNormal(), right);
        if (FMath::Abs(side) < 0.05)
        {
            side = FVector::DotProduct(fallbackOutward.GetSafeNormal(), right);
        }
        if (FMath::Abs(side) < 0.05)
        {
            side = chainIndex % 2 == 0 ? -1.0 : 1.0;
        }
        frame.Outward = side < 0.0 ? -right : right;
        return frame;
    }

    FVector BoundRelaxTarget(const FVector& target)
    {
        const FVector bounded(FMath::Clamp(target.X, 0.06, 0.91),
            FMath::Clamp(target.Y, 0.02, MaxProbeLateral), FMath::Clamp(target.Z, -0.97, -0.06));
        if (bounded.SizeSquared() > FMath::Square(RelaxMaxReach))
        {
            return bounded.GetSafeNormal() * RelaxMaxReach;
        }
        return bounded;
    }

    bool IsRelaxGroundPhase(const FKMAppendageRelaxProbeState& probe)
    {
        return probe.Phase == EKMAppendageRelaxProbePhase::Probe ||
            probe.Phase == EKMAppendageRelaxProbePhase::Sweep;
    }

    bool IsRelaxGroundReachable(const FVector& target)
    {
        return !target.ContainsNaN() && target.X >= 0.06 && target.X <= 0.91 &&
            target.Y >= 0.02 && target.Y <= MaxProbeLateral && target.Z >= -0.97 &&
            target.Z <= -0.06 && target.SizeSquared() <= FMath::Square(RelaxMaxReach);
    }

    bool ResolveRelaxGroundGoal(const FKMAppendageRelaxGroundSample& sample,
        const FAppendageExplorationFrame& frame, const FTransform& meshWorld, const FVector& anchor,
        double chainLength, double chainLengthWorld, double radius, FVector& outTarget)
    {
        if (sample.bIsValid == false || chainLength <= UE_SMALL_NUMBER ||
            chainLengthWorld <= UE_SMALL_NUMBER)
        {
            return false;
        }
        const FVector upWorld = meshWorld.TransformVector(frame.Up).GetSafeNormal();
        const FVector normal = sample.NormalWorld.GetSafeNormal();
        if (FVector::DotProduct(upWorld, normal) < 0.35)
        {
            return false;
        }
        const FVector surface = RelaxFrameCoordinates(frame,
            meshWorld.InverseTransformPosition(sample.PointWorld) - anchor) / chainLength;
        if (IsRelaxGroundReachable(surface) == false)
        {
            return false;
        }

        // Aim slightly below the sphere-center hit point so the filtered
        // free curve actually touches. Final collision validation owns clearance.
        double pressure = FMath::Clamp(FMath::Max(radius * 1.1, chainLengthWorld * 0.025),
            0.0, chainLengthWorld * 0.05);
        outTarget = surface;
        for (int32 iteration = 0; iteration < 6; ++iteration)
        {
            const FVector candidate = RelaxFrameCoordinates(frame,
                meshWorld.InverseTransformPosition(sample.PointWorld - normal * pressure) - anchor) / chainLength;
            if (IsRelaxGroundReachable(candidate))
            {
                outTarget = candidate;
                break;
            }
            pressure *= 0.5;
        }
        return true;
    }

    double RelaxProbeVariation(const FKMAppendageRelaxProbeState& probe, int32 chainIndex)
    {
        // Deterministic but different per chain/cycle; no shared RNG or tick-rate dependency.
        return FMath::Sin(static_cast<double>(probe.Cycle % 127u) * 2.399963 +
            static_cast<double>(chainIndex) * 1.618034);
    }

    void BeginRelaxProbePhase(FKMAppendageRelaxProbeState& probe,
        EKMAppendageRelaxProbePhase phase, int32 chainIndex)
    {
        probe.Phase = phase;
        probe.PhaseSeconds = 0.0;
        probe.StartTarget = probe.Target;
        probe.StartNearSide = probe.NearSide;
        const double variation = RelaxProbeVariation(probe, chainIndex);
        const double timing = 1.0 + 0.14 * variation + (chainIndex % 2 == 0 ? -0.07 : 0.07);
        const double nearSide = 0.12 + 0.04 * variation;
        probe.EndNearSide = nearSide;
        const double farSide = 0.36 + 0.04 * variation;
        const double startSide = probe.bIsSweepOutward == true ? nearSide : farSide;
        const double endSide = probe.bIsSweepOutward == true ? farSide : nearSide;
        switch (phase)
        {
        case EKMAppendageRelaxProbePhase::Reach:
            probe.EndTarget = FVector(0.79, startSide, -0.28);
            probe.PhaseDuration = 0.22 * timing;
            break;
        case EKMAppendageRelaxProbePhase::Probe:
            probe.EndTarget = FVector(0.76 + 0.02 * variation - 0.16 * (startSide - nearSide),
                startSide, -0.42);
            probe.PhaseDuration = 0.42 * timing;
            break;
        case EKMAppendageRelaxProbePhase::Sweep:
            probe.EndTarget = FVector(0.74 + 0.02 * variation - 0.18 * (endSide - nearSide),
                endSide, -0.44);
            probe.PhaseDuration = 0.60 * timing;
            break;
        case EKMAppendageRelaxProbePhase::Lift:
            probe.EndTarget = FVector(0.76, endSide, -0.24 + 0.04 * variation);
            probe.PhaseDuration = 0.22 * timing;
            break;
        }
        // Sweep farther outward without increasing radial reach. Preserve
        // the original target depth and arc-length budget for the hooked shape.
        const double lateral = nearSide + (probe.EndTarget.Y - nearSide) * RelaxMotionRangeScale;
        const double forwardSquared = FMath::Square(probe.EndTarget.X) +
            FMath::Square(probe.EndTarget.Y) - FMath::Square(lateral);
        probe.EndTarget.X = FMath::Sqrt(FMath::Max(FMath::Square(0.06), forwardSquared));
        probe.EndTarget.Y = lateral;
        probe.EndTarget = BoundRelaxTarget(probe.EndTarget);
    }

    void AdvanceRelaxProbe(FKMAppendageRelaxProbeState& probe, int32 chainIndex,
        double deltaSeconds, double travelRate, double speedScale)
    {
        if (probe.bIsInitialized == false)
        {
            probe.bIsInitialized = true;
            probe.bIsSweepOutward = chainIndex % 2 == 0;
            probe.Target = FVector(0.75, 0.20, -0.35);
            probe.FilteredTarget = probe.Target;
            // Start the other antenna at a different action, not a mirrored copy.
            const EKMAppendageRelaxProbePhase initialPhase = chainIndex % 2 == 0 ?
                EKMAppendageRelaxProbePhase::Reach : EKMAppendageRelaxProbePhase::Probe;
            BeginRelaxProbePhase(probe, initialPhase, chainIndex);
        }

        // Clamp real frame time before applying the playback multiplier.
        double remaining = FMath::Clamp(deltaSeconds, 0.0, 0.1) * speedScale *
            FMath::Lerp(1.0, 1.35, FMath::Clamp(travelRate - 1.0, 0.0, 1.0));
        for (int32 iteration = 0; iteration < 4 && remaining > 0.0; ++iteration)
        {
            const double step = FMath::Min(remaining, probe.PhaseDuration - probe.PhaseSeconds);
            probe.PhaseSeconds += step;
            remaining -= step;
            const double alpha = FMath::Clamp(probe.PhaseSeconds / probe.PhaseDuration, 0.0, 1.0);
            const double blend = alpha * alpha * (3.0 - 2.0 * alpha);
            probe.Target = FMath::Lerp(probe.StartTarget, probe.EndTarget, blend);
            probe.NearSide = FMath::Lerp(probe.StartNearSide, probe.EndNearSide, blend);

            // A real distal contact changes the intention to sliding, rather
            // than pushing the same downward target until the timer expires.
            const bool bCanTouch = probe.Phase == EKMAppendageRelaxProbePhase::Reach ||
                probe.Phase == EKMAppendageRelaxProbePhase::Probe;
            if (bCanTouch == true && probe.bHasTipContact == true && probe.PhaseSeconds >= 0.07)
            {
                BeginRelaxProbePhase(probe, EKMAppendageRelaxProbePhase::Sweep, chainIndex);
                continue;
            }
            if (probe.PhaseSeconds + 1.e-8 < probe.PhaseDuration)
            {
                break;
            }
            switch (probe.Phase)
            {
            case EKMAppendageRelaxProbePhase::Reach:
                BeginRelaxProbePhase(probe, EKMAppendageRelaxProbePhase::Probe, chainIndex);
                break;
            case EKMAppendageRelaxProbePhase::Probe:
                BeginRelaxProbePhase(probe, EKMAppendageRelaxProbePhase::Sweep, chainIndex);
                break;
            case EKMAppendageRelaxProbePhase::Sweep:
                BeginRelaxProbePhase(probe, EKMAppendageRelaxProbePhase::Lift, chainIndex);
                break;
            case EKMAppendageRelaxProbePhase::Lift:
                ++probe.Cycle;
                probe.bIsSweepOutward = !probe.bIsSweepOutward;
                BeginRelaxProbePhase(probe, EKMAppendageRelaxProbePhase::Reach, chainIndex);
                break;
            }
        }
    }

    FVector ScaleProbeTarget(const FVector& target, double nearSide, double rangeScale)
    {
        // The existing Relax targets already have a 1.5x range. Do not apply
        // 2.0x or 2.5x on top of that amplitude: use the relative ratio.
        if (rangeScale == RelaxMotionRangeScale)
        {
            return target;
        }

        const double radiusSquared = FMath::Square(target.X) + FMath::Square(target.Y);
        const double maxSide = FMath::Min(MaxProbeLateral,
            FMath::Sqrt(FMath::Max(0.0, radiusSquared - FMath::Square(0.06))));
        const double rangeRatio = rangeScale / RelaxMotionRangeScale;
        const double minSide = FMath::Min(0.02, maxSide);
        const double lateral = FMath::Clamp(nearSide + (target.Y - nearSide) * rangeRatio, minSide, maxSide);
        const double forward = FMath::Sqrt(FMath::Max(FMath::Square(0.06),
            radiusSquared - FMath::Square(lateral)));
        return BoundRelaxTarget(FVector(forward, lateral, target.Z));
    }

    FVector ResolveRelaxTarget(FKMAppendageRelaxProbeState& probe, const FAppendageExplorationFrame& frame,
        const FKMAppendageRelaxGroundSample& ground, const FTransform& meshWorld, const FVector& anchor,
        double chainLength, double chainLengthWorld, double radius, double deltaSeconds,
        double rangeScale, bool& bGroundGuided)
    {
        FVector target = ScaleProbeTarget(probe.Target, probe.NearSide, rangeScale);
        bGroundGuided = false;
        FVector groundTarget = FVector::ZeroVector;
        const FVector upWorld = meshWorld.TransformVector(frame.Up).GetSafeNormal();
        const bool bSideContact = probe.bHasTipContact == true &&
            FVector::DotProduct(probe.ContactNormalWorld, upWorld) < 0.35;
        if (IsRelaxGroundPhase(probe) && ground.Cycle == probe.Cycle && bSideContact == false &&
            ResolveRelaxGroundGoal(ground, frame, meshWorld, anchor, chainLength, chainLengthWorld, radius, groundTarget))
        {
            const double progress = FMath::Clamp(1.65 * probe.PhaseSeconds / probe.PhaseDuration, 0.0, 1.0);
            const double alpha = probe.Phase == EKMAppendageRelaxProbePhase::Sweep ?
                1.0 : progress * progress * (3.0 - 2.0 * progress);
            target = FMath::Lerp(target, groundTarget, alpha);
            bGroundGuided = true;
        }
        else if (probe.Phase == EKMAppendageRelaxProbePhase::Sweep && probe.bHasTipContact == true &&
            chainLength > UE_SMALL_NUMBER && chainLengthWorld > UE_SMALL_NUMBER)
        {
            const FVector rootWorld = meshWorld.TransformPosition(anchor);
            const FVector targetWorld = meshWorld.TransformPosition(
                anchor + RelaxFrameVector(frame, target) * chainLength);
            if (FVector::Distance(rootWorld, probe.ContactPointWorld) <= chainLengthWorld * 1.15)
            {
                // Follow the measured local plane during the sweep. A slight
                // inward intention preserves tactile contact; the solver owns penetration.
                const FVector normal = probe.ContactNormalWorld;
                const double distance = FVector::DotProduct(targetWorld - probe.ContactPointWorld, normal);
                const double pressure = FMath::Min(radius * 0.35, chainLengthWorld * 0.01);
                const double correction = FMath::Clamp(distance + pressure,
                    -chainLengthWorld * 0.65, chainLengthWorld * 0.65);
                const FVector corrected = meshWorld.InverseTransformPosition(targetWorld - normal * correction);
                target = BoundRelaxTarget(RelaxFrameCoordinates(frame, corrected - anchor) / chainLength);
            }
        }
        // Fade in/out the surface-guided target, including when the tip
        // leaves an edge or a cached contact is invalidated.
        const double response = IsRelaxGroundPhase(probe) ? 28.0 : 18.0;
        probe.FilteredTarget = BoundRelaxTarget(FMath::Lerp(probe.FilteredTarget, target,
            ResponseAlpha(response, FMath::Max(0.0, deltaSeconds))));
        return probe.FilteredTarget;
    }

    FVector SampleRelaxBezier(const FVector& goal, double handle, double t)
    {
        const double u = 1.0 - t;
        // A lifted proximal tangent (~25 degrees) and almost vertical
        // downward distal tangent (~84 degrees) define the relaxed hook.
        const FVector rootTangent = FVector(0.90, goal.Y * 0.50, 0.43).GetSafeNormal();
        const FVector tipTangent = FVector(0.10, goal.Y * 0.08, -0.99).GetSafeNormal();
        const FVector hookFirst = rootTangent * handle;
        const FVector hookSecond = goal - tipTangent * (handle * 1.05);

        // Near a very deep floor there is not enough length for the full
        // arch; soften the hook rather than introduce an impossible hairpin.
        const double depth = FMath::Clamp((-goal.Z - 0.62) / 0.28, 0.0, 1.0);
        const double deepWeight = depth * depth * (3.0 - 2.0 * depth);
        const FVector deepFirst = goal * 0.33 + FVector(0.0, 0.0, handle * 0.45);
        const FVector deepSecond = goal * 0.80 + FVector(0.0, 0.0, handle * 1.30);
        const FVector first = FMath::Lerp(hookFirst, deepFirst, deepWeight);
        const FVector second = FMath::Lerp(hookSecond, deepSecond, deepWeight);

        return first * (3.0 * u * u * t) + second * (3.0 * u * t * t) + goal * (t * t * t);
    }

    double RelaxBezierLength(const FVector& target, double handle)
    {
        double length = 0.0;
        FVector previous = FVector::ZeroVector;
        for (int32 index = 1; index <= RelaxCurveSegments; ++index)
        {
            const double t = static_cast<double>(index) / RelaxCurveSegments;
            const FVector point = SampleRelaxBezier(target, handle, t);
            length += FVector::Distance(previous, point);
            previous = point;
        }
        return length;
    }

    void BuildRelaxCurve(const FVector& target, FAppendageRelaxCurve& curve)
    {
        // Solve the tangent handle length such that the hooked curve has unit
        // arc length. The target is not reached by stretching any bone.
        double low = 0.0;
        double high = 2.0;
        for (int32 iteration = 0; iteration < 12; ++iteration)
        {
            const double middle = (low + high) * 0.5;
            if (RelaxBezierLength(target, middle) < 1.0)
            {
                low = middle;
            }
            else
            {
                high = middle;
            }
        }
        const double handle = (low + high) * 0.5;
        curve.Points[0] = FVector::ZeroVector;
        curve.ArcLengths[0] = 0.0;
        for (int32 index = 1; index <= RelaxCurveSegments; ++index)
        {
            const double t = static_cast<double>(index) / RelaxCurveSegments;
            curve.Points[index] = SampleRelaxBezier(target, handle, t);
            curve.ArcLengths[index] = curve.ArcLengths[index - 1] +
                FVector::Distance(curve.Points[index - 1], curve.Points[index]);
        }
    }

    void BuildScaledProbeCurve(const FVector& target, double nearSide, double rangeScale,
        FAppendageRelaxCurve& curve)
    {
        if (rangeScale == RelaxMotionRangeScale)
        {
            BuildRelaxCurve(target, curve);
            return;
        }

        // Reconstruct the baseline lateral angle at exactly the same horizontal
        // radius. The reference is only a virtual curve, so do not clamp its X
        // to the forward goal limit: doing so would shift the real endpoint.
        const double radiusSquared = FMath::Square(target.X) + FMath::Square(target.Y);
        const double maxSide = FMath::Sqrt(FMath::Max(0.0, radiusSquared - FMath::Square(0.06)));
        const double nearRatio = RelaxMotionRangeScale / rangeScale;
        const double lateral = FMath::Clamp(nearSide + (target.Y - nearSide) * nearRatio, 0.0, maxSide);
        const double forward = FMath::Sqrt(FMath::Max(0.0, radiusSquared - FMath::Square(lateral)));
        const FVector reference(forward, lateral, target.Z);
        BuildRelaxCurve(reference, curve);

        const double yaw = FMath::Atan2(target.Y, target.X) - FMath::Atan2(reference.Y, reference.X);
        const FQuat rotation(FVector::UpVector, yaw);
        for (int32 index = 0; index <= RelaxCurveSegments; ++index)
        {
            curve.Points[index] = rotation.RotateVector(curve.Points[index]);
        }
    }

    FVector SampleRelaxCurve(const FAppendageRelaxCurve& curve, double fraction)
    {
        const double distance = FMath::Clamp(fraction, 0.0, 1.0) * curve.ArcLengths[RelaxCurveSegments];
        for (int32 index = 1; index <= RelaxCurveSegments; ++index)
        {
            if (distance <= curve.ArcLengths[index])
            {
                const double segment = curve.ArcLengths[index] - curve.ArcLengths[index - 1];
                const double alpha = segment > UE_SMALL_NUMBER ?
                    (distance - curve.ArcLengths[index - 1]) / segment : 0.0;
                return FMath::Lerp(curve.Points[index - 1], curve.Points[index], alpha);
            }
        }
        return curve.Points[RelaxCurveSegments];
    }

    FVector RelaxProbeDirection(const FAppendageRelaxCurve& curve, const FAppendageExplorationFrame& frame,
        double startFraction, double endFraction, double shapePhase, double sideBias,
        double contactWeight, double rangeScale)
    {
        const FVector chord = SampleRelaxCurve(curve, endFraction) - SampleRelaxCurve(curve, startFraction);
        const FVector direction = SafeDirection(RelaxFrameVector(frame, chord), frame.Forward);
        // Subtle muscular motion rides on the deliberate probing, not vice versa.
        const double fraction = (startFraction + endFraction) * 0.5;
        const double wave = FMath::DegreesToRadians(2.5 * rangeScale * fraction *
            FMath::Sin(shapePhase - 3.0 * fraction + sideBias * 0.6) * (1.0 - contactWeight));
        return FQuat(frame.Outward, wave).RotateVector(direction).GetSafeNormal();
    }

    void CaptureRelaxTipContact(FKMAppendageChainState& state, const FTransform& meshWorld, double radius)
    {
        FKMAppendageRelaxProbeState& probe = state.RelaxProbe;
        probe.bHasTipContact = false;
        if (state.Positions.Num() < 2)
        {
            return;
        }
        const FVector tipWorld = meshWorld.TransformPosition(state.Positions.Last());
        const double tolerance = FMath::Max(radius * 1.5 + ContactSkinWorld,
            state.Exploration.ChainLengthWorld * 0.025);
        double bestDistance = tolerance;
        for (const FKMAppendageContactPlane& plane : state.ContactPlanes)
        {
            if (plane.bIsHard == false || plane.bIsInitialOverlap == true ||
                plane.LinkIndex < state.Links.Num() - 2 || plane.NormalWorld.IsNearlyZero())
            {
                continue;
            }
            const FVector offset = tipWorld - plane.PointWorld;
            const double distance = FMath::Abs(FVector::DotProduct(offset, plane.NormalWorld));
            const double tangentDistance = FVector::VectorPlaneProject(offset, plane.NormalWorld).SizeSquared();
            if (distance > bestDistance || tangentDistance > FMath::Square(plane.PatchRadiusWorld))
            {
                continue;
            }
            bestDistance = distance;
            probe.bHasTipContact = true;
            probe.ContactPointWorld = plane.PointWorld;
            probe.ContactNormalWorld = plane.NormalWorld;
        }
    }

    double ExplorationRoll(const FKMAppendageExplorationState& state, double fraction, const FAppendageMotionProfile& profile, double sideBias)
    {
        const double phase = state.ShapePhase - 4.4 * fraction + sideBias * 0.18;
        const double sweepPhase = state.SweepPhase - 1.7 * fraction + sideBias * 0.35;
        const double envelope = fraction * (0.6 + 0.4 * fraction);
        const double twist = 0.70 * FMath::Sin(phase + 2.1) + 0.30 * FMath::Sin(sweepPhase + 0.8);
        return profile.WaveScale * 5.0 * (state.MotionRangeScale / RelaxMotionRangeScale) *
            envelope * twist * sideBias;
    }

    double ExplorationShapeWeight(double contactAnimationWeight)
    {
        // Artistic deformation fades while actively constrained by geometry.
        // Do not use corrected bone transforms as new animation history.
        return FMath::Lerp(1.0, 0.20, contactAnimationWeight);
    }

    void UpdateExplorationContactWeight(FKMAppendageChainState& state, double deltaSeconds)
    {
        double pressure = 0.0;
        if (state.bHasPose == true)
        {
            for (const double influence : state.PreviousContactInfluences)
            {
                pressure = FMath::Max(pressure, influence);
            }
            for (const FKMAppendageLinkState& link : state.Links)
            {
                if (link.VisibleContact.bIsActive == true || link.DesiredContact.bIsActive == true ||
                    link.MotionContact.bIsActive == true || link.SupportContact.bIsActive == true)
                {
                    pressure = 1.0;
                    break;
                }
            }
        }
        FKMAppendageExplorationState& animation = state.Exploration;
        const double response = pressure > animation.ContactAnimationWeight ? 24.0 : 3.5;
        animation.ContactAnimationWeight = FMath::Clamp(FMath::Lerp(animation.ContactAnimationWeight,
            FMath::Clamp(pressure, 0.0, 1.0), ResponseAlpha(response, deltaSeconds)), 0.0, 1.0);
    }

    void UpdateExplorationTravel(FKMAppendageExplorationState& exploration,
        const FVector& rootWorld, const FVector& previousRootWorld, bool bHasPrevious,
        double chainLengthWorld, double deltaSeconds, const FAppendageMotionProfile& profile)
    {
        double speed = 0.0;
        if (bHasPrevious == true && deltaSeconds > UE_SMALL_NUMBER)
        {
            const double displacement = FVector::Distance(rootWorld, previousRootWorld);
            // Ignore discontinuous relocation; use actual root motion rather
            // than configured character speed so walls/ceilings work too.
            if (displacement <= FMath::Max(150.0, chainLengthWorld * 0.5))
            {
                speed = displacement / deltaSeconds;
            }
        }
        exploration.RootWorldSpeed = FMath::Lerp(exploration.RootWorldSpeed, speed,
            ResponseAlpha(9.0, deltaSeconds));
        const double travel = FMath::Clamp(exploration.RootWorldSpeed /
            FMath::Max(100.0, chainLengthWorld * 1.6), 0.0, 1.0);
        exploration.TravelRate = 1.0 + profile.MovementBoost * travel;
    }

    void AdvanceMotionProfile(FKMAppendageExplorationState& state,
        EKMAppendageMotionState motionState, double deltaSeconds,
        const FAppendageMotionProfile& profile)
    {
        constexpr double twoPi = 6.28318530717958647692;
        const double targetRange = GetMotionRangeScale(motionState);
        const double targetSpeed = GetMotionSpeedScale(motionState);
        const double alpha = state.bIsInitialized == true ? ResponseAlpha(8.0, deltaSeconds) : 1.0;
        state.bIsInitialized = true;
        state.MotionRangeScale = FMath::Lerp(state.MotionRangeScale, targetRange, alpha);
        state.MotionSpeedScale = FMath::Lerp(state.MotionSpeedScale, targetSpeed, alpha);

        // Advance the existing clocks without resetting phase on a state switch.
        const double travel = FMath::Clamp(state.TravelRate - 1.0, 0.0, 1.0);
        state.MotionClockRate = 0.80 * profile.FrequencyScale * state.MotionSpeedScale *
            (1.0 + 0.12 * travel) * FMath::Lerp(1.0, 0.80, state.ContactAnimationWeight);
        const double step = FMath::Clamp(deltaSeconds, 0.0, 0.1);
        state.ShapePhase = FMath::Fmod(state.ShapePhase + twoPi * state.MotionClockRate * step, twoPi);
        state.SweepPhase = FMath::Fmod(state.SweepPhase + twoPi * state.MotionClockRate * 0.48 * step, twoPi);
    }

    void AdvanceSharedExploration(FKMAppendageExplorationState& shared,
        const TArray<FKMAppendageChainState>& chains, EKMAppendageMotionState motionState,
        double deltaSeconds, const FAppendageMotionProfile& profile)
    {
        double travelRate = 0.0;
        double contactWeight = 0.0;
        int32 chainCount = 0;
        for (const FKMAppendageChainState& chain : chains)
        {
            if (chain.Bones.Num() < 2)
            {
                continue;
            }
            travelRate += chain.Exploration.TravelRate;
            contactWeight += chain.Exploration.ContactAnimationWeight;
            ++chainCount;
        }
        if (chainCount <= 0)
        {
            return;
        }
        shared.TravelRate = travelRate / static_cast<double>(chainCount);
        shared.ContactAnimationWeight = contactWeight / static_cast<double>(chainCount);
        AdvanceMotionProfile(shared, motionState, deltaSeconds, profile);
    }

    FVector FollowExplorationMotion(FKMAppendageLinkState& link, const FQuat& headWorld,
        const FVector& desiredWorld, const FVector& initialWorld, double fraction, double travelRate,
        double deltaSeconds, const FAppendageMotionProfile& profile)
    {
        if (link.bHasExplorationHistory == false)
        {
            link.ExplorationHeadWorld = headWorld;
            link.ExplorationLocalDirection = headWorld.UnrotateVector(initialWorld).GetSafeNormal();
            link.bHasExplorationHistory = true;
        }
        // Fast animation inside a slowly turning inertial frame. Increasing
        // the scan speed must not make the head rotation snap the antenna.
        const double headResponse = FMath::Lerp(profile.RootHeadResponse, profile.TipHeadResponse, fraction);
        link.ExplorationHeadWorld = FQuat::Slerp(link.ExplorationHeadWorld, headWorld,
            ResponseAlpha(headResponse, deltaSeconds)).GetNormalized();
        const FVector localTarget = headWorld.UnrotateVector(desiredWorld).GetSafeNormal();
        const double localResponse = FMath::Lerp(profile.RootMotionResponse, profile.TipMotionResponse, fraction) *
            FMath::Lerp(1.0, 1.35, FMath::Clamp(travelRate - 1.0, 0.0, 1.0));
        link.ExplorationLocalDirection = BlendDirection(link.ExplorationLocalDirection, localTarget,
            ResponseAlpha(localResponse, deltaSeconds));
        return SafeDirection(link.ExplorationHeadWorld.RotateVector(link.ExplorationLocalDirection), desiredWorld);
    }

    double SignedSagittalAngle(const FAppendageExplorationFrame& frame, const FVector& direction)
    {
        return FMath::RadiansToDegrees(FMath::Atan2(
            FVector::DotProduct(direction, frame.Up), FVector::DotProduct(direction, frame.Forward)));
    }

    double SignedExplorationYaw(const FAppendageExplorationFrame& frame, const FVector& direction)
    {
        return FMath::RadiansToDegrees(FMath::Atan2(
            FVector::DotProduct(direction, frame.Outward),
            FVector::DotProduct(direction, frame.Forward)));
    }

    FVector LimitExplorationBend(const FVector& previous, const FVector& direction, double maxDegrees)
    {
        if (previous.IsNearlyZero() == true || direction.IsNearlyZero() == true)
        {
            return direction;
        }
        const double angle = FMath::RadiansToDegrees(FMath::Acos(
            FMath::Clamp(FVector::DotProduct(previous, direction), -1.0, 1.0)));
        return angle > maxDegrees ? BlendDirection(previous, direction, maxDegrees / angle) : direction;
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
        const UPrimitiveComponent* component = hit.GetComponent();
        contact.bIsDynamic = component != nullptr && component->GetCollisionObjectType() != ECC_WorldStatic;
        contact.ColliderId = component != nullptr ? component->GetUniqueID() : 0;
        contact.bIsInitialOverlap = hit.bStartPenetrating;
        contact.bIsSupport = false;
        contact.Weight = 1.0;
        contact.MissSeconds = 0.0;
    }

    void CollectContactPlane(FKMAppendageChainState& state, FKMAppendageContactState& contact,
        int32 linkIndex, const FTransform& meshWorld, bool bCollisionEnabled, double deltaTime, bool bWorldDynamic)
    {
        if (contact.bIsDynamic == true && (bWorldDynamic == false || contact.bIsActive == false))
        {
            contact = FKMAppendageContactState{};
            return;
        }
        if (bCollisionEnabled == true && contact.bIsActive == true)
        {
            // Hard contact: do not wait for a response blend before blocking.
            contact.Weight = 1.0;
            contact.MissSeconds = 0.0;
        }
        else
        {
            contact.MissSeconds += deltaTime;
            // A missed contact is soft immediately, not a full-strength stale wall.
            contact.Weight = FMath::Min(contact.Weight, 0.80);
            if (contact.bIsSupport == true)
            {
                // A missed support sweep is never a hard constraint. Fade
                // immediately; the next real sweep may re-establish support.
                contact.Weight *= FMath::Exp(-SupportReleaseResponse * deltaTime);
            }
            if (contact.bIsSupport == false && (bCollisionEnabled == false || contact.MissSeconds > ContactHoldSeconds))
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
        plane.PointWorld = contact.PointWorld;
        plane.NormalWorld = contact.NormalWorld;
        plane.ColliderId = contact.ColliderId;
        plane.bIsInitialOverlap = contact.bIsInitialOverlap;
        plane.bIsDynamic = contact.bIsDynamic;
        plane.bIsSupport = contact.bIsSupport;
        const double normalScale = (meshWorld.GetRotation().UnrotateVector(contact.NormalWorld) *
            meshWorld.GetScale3D()).Size();
        plane.SupportGap = state.ContactSupportDistance / FMath::Max(normalScale, static_cast<double>(UE_SMALL_NUMBER));
        const double strength = FMath::Clamp(
            contact.Weight * (bCollisionEnabled == true ? 1.0 : state.ControlWeight), 0.0, 1.0);
        // A fading plane must not become effectively hard just because it is
        // evaluated many times within a single solve. Full strength stays hard.
        plane.Strength = strength;
        plane.bIsHard = bCollisionEnabled == true && contact.bIsActive == true;
        plane.Weight = 1.0 - FMath::Pow(1.0 - strength,
            1.0 / (SolverIterations + 2 * FinalDirectionIterations));
        const double patchRadius = FMath::Max(state.Lengths[linkIndex] * PatchLengthMultiplier, 2.0);
        plane.PatchRadiusSquared = FMath::Square(patchRadius);
        const FVector offset = state.DesiredPositions[linkIndex + 1] - state.DesiredPositions[linkIndex];
        plane.PatchRadiusWorld = FMath::Max(meshWorld.TransformVector(offset).Size() * PatchLengthMultiplier, 2.0);


    }

    bool AffectsPoint(const FKMAppendageContactPlane& plane, int32 pointIndex, const FVector& point)
    {
        const int32 forwardLinks = plane.bIsHard == true && plane.bIsDynamic == false ?
            HardForwardNeighborLinks : ContactNeighborLinks;
        if (pointIndex < plane.LinkIndex - ContactNeighborLinks ||
            pointIndex > plane.LinkIndex + 1 + forwardLinks)
        {
            return false;
        }
        // Even the original link must remain within the sampled contact patch.
        // A stale plane is additionally bounded in the normal direction.
        const FVector offset = point - plane.Point;
        const double distance = FVector::DotProduct(offset, plane.Normal);
        if (plane.bIsHard == false && FMath::Square(distance) > plane.PatchRadiusSquared)
        {
            return false;
        }
        const FVector tangent = FVector::VectorPlaneProject(offset, plane.Normal);
        return tangent.SizeSquared() <= plane.PatchRadiusSquared;
    }

    void ProjectContacts(FKMAppendageChainState& state)
    {
        for (const FKMAppendageContactPlane& plane : state.ContactPlanes)
        {
            const int32 first = FMath::Max(1, plane.LinkIndex - ContactNeighborLinks);
            const int32 forwardLinks = plane.bIsHard == true && plane.bIsDynamic == false ?
                HardForwardNeighborLinks : ContactNeighborLinks;
            const int32 last = FMath::Min(state.Positions.Num() - 1, plane.LinkIndex + 1 + forwardLinks);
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

    struct FAppendageDirectionCap
    {
        FVector Normal;
        double Minimum = 0.0;
        bool bIsBend = false;
    };

    using FAppendageDirectionCaps = TArray<FAppendageDirectionCap, TInlineAllocator<24>>;

    FVector CapBoundary(const FVector& normal, double minimum, const FVector& target,
        const FVector& preferred)
    {
        const double cosine = FMath::Clamp(minimum, -1.0, 1.0);
        FVector tangent = FVector::VectorPlaneProject(target, normal);
        if (tangent.SizeSquared() < 0.04)
        {
            tangent = FVector::VectorPlaneProject(preferred, normal);
        }
        tangent = MakePerpendicular(normal, tangent);
        return SafeDirection(normal * cosine +
            tangent * FMath::Sqrt(FMath::Max(0.0, 1.0 - cosine * cosine)), normal);
    }

    void AddPlaneCap(FAppendageDirectionCaps& caps, const FVector& start, double length,
        const FKMAppendageContactPlane& plane)
    {
        const double minimum = -FVector::DotProduct(start - plane.Point, plane.Normal) / length;
        if (minimum > -1.0)
        {
            caps.Add(FAppendageDirectionCap{plane.Normal, minimum, false});
        }
    }

    // Search the spherical cap intersection instead of alternating bend and
    // collision projections (which let the final plane undo the bend limit).
    // Collision wins if the immutable predecessor makes the caps infeasible.
    FVector SolveDirectionCaps(const FAppendageDirectionCaps& caps, const FVector& target,
        const FVector& preferred, bool& bInfeasible)
    {
        constexpr double tolerance = 1.e-6;
        FVector best = target;
        double bestCollision = 1.e30;
        double bestBend = 1.e30;
        double bestScore = -1.e30;
        const FVector stable = SafeDirection(preferred, target);

        const auto consider = [&](const FVector& candidate)
        {
            const FVector direction = candidate.GetSafeNormal();
            if (direction.IsNearlyZero() == true || direction.ContainsNaN() == true)
            {
                return;
            }
            double collision = 0.0;
            double bend = 0.0;
            for (const FAppendageDirectionCap& cap : caps)
            {
                const double violation = FMath::Max(0.0, cap.Minimum -
                    FVector::DotProduct(direction, cap.Normal));
                if (cap.bIsBend == true)
                {
                    bend = FMath::Max(bend, violation);
                }
                else
                {
                    collision = FMath::Max(collision, violation);
                }
            }
            const double score = FVector::DotProduct(direction, target) +
                0.20 * FVector::DotProduct(direction, stable);
            if (collision < bestCollision - tolerance ||
                (FMath::Abs(collision - bestCollision) <= tolerance &&
                    (bend < bestBend - tolerance ||
                        (FMath::Abs(bend - bestBend) <= tolerance && score > bestScore))))
            {
                best = direction;
                bestCollision = collision;
                bestBend = bend;
                bestScore = score;
            }
        };

        consider(target);
        if (bestCollision <= tolerance && bestBend <= tolerance)
        {
            bInfeasible = false;
            return target;
        }

        const FVector objective = SafeDirection(target + stable * 0.20, target);
        consider(stable);
        consider(objective);
        for (int32 index = 0; index < caps.Num(); ++index)
        {
            const FAppendageDirectionCap& first = caps[index];
            const double firstMin = FMath::Clamp(first.Minimum, -1.0, 1.0);
            consider(first.Normal);
            consider(CapBoundary(first.Normal, firstMin, objective, stable));
            consider(CapBoundary(first.Normal, firstMin, stable, objective));
            for (int32 other = index + 1; other < caps.Num(); ++other)
            {
                const FAppendageDirectionCap& second = caps[other];
                const double secondMin = FMath::Clamp(second.Minimum, -1.0, 1.0);
                const double dot = FVector::DotProduct(first.Normal, second.Normal);
                const double determinant = 1.0 - dot * dot;
                // Also consider compromise directions in an infeasible corner.
                consider(first.Normal + second.Normal);
                if (determinant <= tolerance)
                {
                    continue;
                }
                const FVector base = first.Normal * ((firstMin - dot * secondMin) / determinant) +
                    second.Normal * ((secondMin - dot * firstMin) / determinant);
                const double heightSquared = 1.0 - base.SizeSquared();
                if (heightSquared >= -tolerance)
                {
                    const FVector axis = FVector::CrossProduct(first.Normal, second.Normal).GetSafeNormal();
                    const FVector offset = axis * FMath::Sqrt(FMath::Max(0.0, heightSquared));
                    consider(base + offset);
                    consider(base - offset);
                }
            }
        }
        bInfeasible = bestCollision > tolerance || bestBend > tolerance;
        return best;
    }

    void AddLookAheadCaps(FKMAppendageChainState& state, int32 linkIndex,
        const FVector& start, const FVector& target, FAppendageDirectionCaps& caps, bool bCurvatureRepair = false)
    {
        if (linkIndex + 1 >= state.Lengths.Num() ||
            state.ContactInfluences[linkIndex + 1] <= 0.01)
        {
            return;
        }
        const double length = state.Lengths[linkIndex];
        const double nextLength = state.Lengths[linkIndex + 1];
        if (length <= UE_SMALL_NUMBER || nextLength <= UE_SMALL_NUMBER)
        {
            return;
        }
        const int32 horizon = bCurvatureRepair == true ? CurvatureRepairLinks : 1;
        const int32 last = FMath::Min(state.Lengths.Num() - 1, linkIndex + horizon);
        for (const FKMAppendageContactPlane& plane : state.ContactPlanes)
        {
            if (plane.bIsHard == false)
            {
                continue;
            }
            const double distance = FVector::DotProduct(start - plane.Point, plane.Normal);
            const double currentCosine = FVector::DotProduct(target, plane.Normal);
            double requiredCosine = currentCosine;
            FVector predicted = start + target * length;
            for (int32 future = linkIndex + 1; future <= last; ++future)
            {
                const double futureLength = state.Lengths[future];
                const FVector futureDirection = SafeDirection(state.Positions[future + 1] -
                    state.Positions[future], target);
                predicted += futureDirection * futureLength;
                if (futureLength <= UE_SMALL_NUMBER ||
                    AffectsPoint(plane, future + 1, predicted) == false)
                {
                    continue;
                }
                const auto reach = [&](double cosine)
                {
                    double angle = FMath::Acos(FMath::Clamp(cosine, -1.0, 1.0));
                    double result = distance + length * cosine;
                    for (int32 step = linkIndex + 1; step <= future; ++step)
                    {
                        const double limit = FMath::Acos(FMath::Clamp(state.BendCosines[step - 1], -1.0, 1.0));
                        // A smaller preferred turn distributes curvature earlier.
                        const double preferred = bCurvatureRepair == true ?
                            FMath::Min(limit, FMath::DegreesToRadians(CurvaturePreferredDegrees)) : limit;
                        angle = FMath::Max(0.0, angle - preferred);
                        result += state.Lengths[step] * FMath::Cos(angle);
                    }
                    return result;
                };
                if (reach(requiredCosine) >= 0.0 || reach(1.0) < 0.0)
                {
                    continue;
                }
                double low = FMath::Clamp(requiredCosine, -1.0, 1.0);
                double high = 1.0;
                for (int32 step = 0; step < 16; ++step)
                {
                    const double mid = 0.5 * (low + high);
                    if (reach(mid) >= 0.0)
                    {
                        high = mid;
                    }
                    else
                    {
                        low = mid;
                    }
                }
                requiredCosine = high;
            }
            if (requiredCosine > currentCosine + 1.e-6)
            {
                // Predictive constraint is secondary to actual collision.
                caps.Add(FAppendageDirectionCap{plane.Normal, requiredCosine, true});
                if (state.Trace.bIsSampling == true)
                {
                    ++state.Trace.LookAheadCaps;
                }
            }
        }
    }

    FVector DampenSurfaceDirection(FKMAppendageChainState& state, int32 linkIndex,
        const FVector& start, const FVector& direction, const FVector& freeDirection, double length,
        bool bFinalPass)
    {
        if (state.bIsPersistentContactEnabled == false || state.bHasPose == false ||
            state.PreviousSurfacePoints.IsValidIndex(linkIndex + 1) == false)
        {
            return direction;
        }
        const FVector previousEnd = state.PreviousSurfacePoints[linkIndex + 1];
        const FVector previousDirection = SafeDirection(previousEnd - state.PreviousSurfacePoints[linkIndex], direction);
        const FVector freeEnd = start + freeDirection * length;
        const FVector candidateEnd = start + direction * length;
        const FKMAppendageContactPlane* best = nullptr;
        double bestScore = -1.e30;
        double weight = 0.0;
        for (const FKMAppendageContactPlane& plane : state.ContactPlanes)
        {
            if ((plane.bIsSupport == false && plane.bIsHard == false) ||
                AffectsPoint(plane, linkIndex + 1, previousEnd) == false ||
                AffectsPoint(plane, linkIndex + 1, candidateEnd) == false)
            {
                continue;
            }
            const double previousDistance = FVector::DotProduct(previousEnd - plane.Point, plane.Normal);
            if (FMath::Abs(previousDistance) > plane.SupportGap * 1.5)
            {
                continue;
            }
            const double freeDistance = FVector::DotProduct(freeEnd - plane.Point, plane.Normal);
            const double releaseScale = freeDistance > plane.SupportGap ?
                FMath::Clamp(1.0 - (freeDistance - plane.SupportGap) /
                    FMath::Max(plane.SupportGap, static_cast<double>(UE_SMALL_NUMBER)), 0.0, 1.0) : 1.0;
            const double strength = plane.Strength * (plane.bIsSupport == true ? 1.0 : 0.55) * releaseScale;
            const double score = 100.0 * strength - FMath::Abs(previousDistance) -
                0.5 * FMath::Abs(plane.LinkIndex - linkIndex);
            if (strength > UE_SMALL_NUMBER && score > bestScore)
            {
                best = &plane;
                bestScore = score;
                weight = strength;
            }
        }
        if (best == nullptr)
        {
            return direction;
        }

        // Only damp a genuine outward bounce while the free pose is still
        // driving toward the surface. Do not fight inward collision correction
        // or damp normal changes that are already tiny and smooth.
        const FVector normal = best->Normal;
        const double response = ResponseAlpha(state.ContactDampingResponse, state.ContactFrameSeconds);
        const double currentCosine = FVector::DotProduct(direction, normal);
        const double freeDistance = FVector::DotProduct(freeEnd - best->Point, normal);
        const double previousDistance = FVector::DotProduct(previousEnd - best->Point, normal);
        const double startDistance = FVector::DotProduct(start - best->Point, normal);
        const double targetDistance = startDistance + currentCosine * length;
        const double outwardStep = targetDistance - FMath::Max(0.0, previousDistance);
        double deadZone = FMath::Max(best->SupportGap * 0.20, length * 0.025);
        // While an actually revalidated static support is still being pressed,
        // suppress sub-centimeter outward chatter as well. The old dead zone
        // was large on long antenna links; release still uses the free target.
        if (state.bIsTransitionDampingEnabled == true && bFinalPass == true &&
            best->bIsHard == true && best->bIsSupport == true && best->bIsDynamic == false &&
            FVector::DotProduct(state.DesiredPositions[linkIndex + 1] - best->Point, normal) <= best->SupportGap * 0.25)
        {
            deadZone = FMath::Min(deadZone, TransitionDeadZoneWorld * best->SupportGap /
                FMath::Max(state.ContactSupportDistance, static_cast<double>(UE_SMALL_NUMBER)));
        }
        if (freeDistance > best->SupportGap * 0.25 || outwardStep <= deadZone)
        {
            return direction;
        }

        // Dampen the endpoint's displacement along one representative normal;
        // keep its tangential heading independent. Unlike repeated direction
        // blending this cannot accumulate damping from duplicate surface samples.
        const double excess = outwardStep - deadZone;
        const double correctedDistance = targetDistance - excess * weight * (1.0 - response);
        double cosine = (correctedDistance - startDistance) / length;
        cosine = FMath::Clamp(cosine, -1.0, 1.0);
        FVector tangent = FVector::VectorPlaneProject(direction, normal);
        if (tangent.SizeSquared() < 0.04)
        {
            tangent = FVector::VectorPlaneProject(previousDirection, normal);
        }
        tangent = MakePerpendicular(normal, tangent);
        const FVector damped = SafeDirection(normal * cosine +
            tangent * FMath::Sqrt(FMath::Max(0.0, 1.0 - cosine * cosine)), direction);
        if (bFinalPass == true && state.Trace.bIsSampling == true)
        {
            ++state.Trace.DampedLinks;
        }
        return damped;
    }

    // A surface can support the distal chain while proximal links remain clear.
    // Filter the normal part of their motion only, using the approaching static
    // contact as a reference. The root itself and hard collision caps are immutable.
    FVector DampenTransitionDirection(FKMAppendageChainState& state, int32 linkIndex,
        const FVector& start, const FVector& direction, double length, bool bFinalPass)
    {
        if (state.bIsTransitionDampingEnabled == false || state.bIsPersistentContactEnabled == false ||
            state.bHasPose == false || length <= UE_SMALL_NUMBER ||
            state.ContactFrameSeconds <= UE_SMALL_NUMBER ||
            state.ContactFrameSeconds > TransitionMaxHistoryFrameSeconds ||
            state.PreviousSurfacePoints.IsValidIndex(linkIndex + 1) == false ||
            state.ContactInfluences.IsValidIndex(linkIndex + 1) == false ||
            state.ContactInfluences[linkIndex + 1] <= 0.01)
        {
            return direction;
        }

        const FVector previousEnd = state.PreviousSurfacePoints[linkIndex + 1];
        const FVector candidateEnd = start + direction * length;
        const FKMAppendageContactPlane* best = nullptr;
        double bestScore = -1.e30;
        double weight = 0.0;
        for (const FKMAppendageContactPlane& plane : state.ContactPlanes)
        {
            const int32 distance = plane.LinkIndex - linkIndex;
            if (plane.bIsHard == false || plane.bIsDynamic == true ||
                (plane.bIsInitialOverlap == true && plane.bIsSideCorrected == false) ||
                distance < 1 || distance > TransitionDampingLinks ||
                plane.SupportGap <= UE_SMALL_NUMBER ||
                state.DesiredPositions.IsValidIndex(plane.LinkIndex + 1) == false)
            {
                continue;
            }

            const FVector previousOffset = previousEnd - plane.Point;
            const FVector candidateOffset = candidateEnd - plane.Point;
            const double previousDistance = FVector::DotProduct(previousOffset, plane.Normal);
            const double candidateDistance = FVector::DotProduct(candidateOffset, plane.Normal);
            // Leave the actual supported endpoints to the original contact
            // damping and collision constraints. Never delay corrective pushout.
            const double nearGap = 0.5 * plane.SupportGap;
            const double farGap = plane.SupportGap + length * (distance + 1);
            if (previousDistance <= nearGap || candidateDistance <= nearGap ||
                previousDistance > farGap || candidateDistance > farGap ||
                FVector::VectorPlaneProject(previousOffset, plane.Normal).SizeSquared() > plane.PatchRadiusSquared ||
                FVector::VectorPlaneProject(candidateOffset, plane.Normal).SizeSquared() > plane.PatchRadiusSquared)
            {
                continue;
            }

            // Check pressure at the downstream contact, not the free direction
            // of this proximal link. Release immediately when the free chain
            // actually lifts away from the sampled surface.
            const double freeDistance = FVector::DotProduct(
                state.DesiredPositions[plane.LinkIndex + 1] - plane.Point, plane.Normal);
            const double pressure = FMath::Clamp(1.0 - freeDistance /
                (2.0 * plane.SupportGap), 0.0, 1.0);
            const double falloff = 1.0 - static_cast<double>(distance - 1) /
                static_cast<double>(TransitionDampingLinks);
            const double clearanceFade = FMath::Clamp((FMath::Min(previousDistance, candidateDistance) -
                nearGap) / FMath::Max(nearGap, static_cast<double>(UE_SMALL_NUMBER)), 0.0, 1.0);
            const double strength = falloff * pressure * clearanceFade * plane.Strength *
                (plane.bIsSupport == true ? 1.0 : 0.65);
            const double score = strength * 100.0 - distance -
                0.01 * FMath::Abs(previousDistance);
            if (strength > 0.01 && score > bestScore)
            {
                best = &plane;
                bestScore = score;
                weight = strength;
            }
        }
        if (best == nullptr)
        {
            return direction;
        }

        const FVector normal = best->Normal;
        const double normalScale = state.ContactSupportDistance / best->SupportGap;
        if (normalScale <= UE_SMALL_NUMBER)
        {
            return direction;
        }
        const double rawStep = FVector::DotProduct(candidateEnd - previousEnd, normal);
        const double rootStep = FVector::DotProduct(state.DesiredPositions[0] -
            state.PreviousSurfacePoints[0], normal);
        if (FMath::Abs(rootStep) > length * 2.0)
        {
            return direction;
        }
        const double rootFollow = static_cast<double>(best->LinkIndex - linkIndex) /
            static_cast<double>(TransitionDampingLinks + 1);
        // Preserve the share of movement inherited from the head. Clamp the
        // reference so the filter can slow a step, never reverse or amplify it.
        const double rootCarry = FMath::Clamp(rootStep * rootFollow,
            FMath::Min(0.0, rawStep), FMath::Max(0.0, rawStep));
        const double residual = rawStep - rootCarry;
        const double deadZone = TransitionDeadZoneWorld / normalScale;
        if (FMath::Abs(residual) <= deadZone)
        {
            return direction;
        }

        const FKMAppendageLinkState& link = state.Links[linkIndex];
        const bool bHistoryMatches = FVector::DotProduct(link.PreviousSupportNormal, best->NormalWorld) > 0.95;
        const double previousRelativeStep = (link.PreviousNormalStep -
            FVector::DotProduct(state.PreviousRootWorldStep, best->NormalWorld) * rootFollow) / normalScale;
        // The previous final normal step is stored regardless of logging.
        // Stronger suppression on a true residual reversal, not on head motion.
        const bool bReversal = bHistoryMatches == true && previousRelativeStep * residual < 0.0 &&
            FMath::Abs(previousRelativeStep) > deadZone;
        const double response = ResponseAlpha(state.ContactDampingResponse, state.ContactFrameSeconds);
        const double damping = FMath::Clamp(weight * (1.0 - response) *
            (bReversal == true ? 1.0 : 0.55), 0.0, 0.85);
        const double filteredStep = rootCarry + residual * (1.0 - damping);
        const double currentCosine = FVector::DotProduct(direction, normal);
        const double targetCosine = FMath::Clamp(currentCosine + (filteredStep - rawStep) / length, -1.0, 1.0);
        // Smooth the temporal target without introducing a new sharp bend.
        const double currentAngle = FMath::Acos(FMath::Clamp(currentCosine, -1.0, 1.0));
        const double targetAngle = FMath::Acos(targetCosine);
        // The bound limits only this optional correction, not physical contact.
        const double maxCorrectionAngle = FMath::DegreesToRadians(2.0);
        const double cosine = FMath::Cos(FMath::Clamp(targetAngle,
            currentAngle - maxCorrectionAngle, currentAngle + maxCorrectionAngle));
        const double achievableStep = rawStep + (cosine - currentCosine) * length;
        if (FMath::Abs(achievableStep - rawStep) * normalScale < 0.005)
        {
            return direction;
        }

        const FVector previousDirection = SafeDirection(previousEnd -
            state.PreviousSurfacePoints[linkIndex], direction);
        FVector tangent = FVector::VectorPlaneProject(direction, normal);
        if (tangent.SizeSquared() < 0.04)
        {
            tangent = FVector::VectorPlaneProject(previousDirection, normal);
        }
        tangent = MakePerpendicular(normal, tangent);
        const FVector result = SafeDirection(normal * cosine +
            tangent * FMath::Sqrt(FMath::Max(0.0, 1.0 - cosine * cosine)), direction);
        if (bFinalPass == true && state.Trace.bIsSampling == true)
        {
            ++state.Trace.TransitionDampedLinks;
            state.Trace.MaxTransitionReduction = FMath::Max(state.Trace.MaxTransitionReduction,
                FMath::Abs(achievableStep - rawStep) * normalScale);
            if (state.Trace.Links.IsValidIndex(linkIndex) == true)
            {
                FKMAppendageTraceLink& trace = state.Trace.Links[linkIndex];
                trace.bIsTransitionDamped = true;
                trace.TransitionSourceLink = best->LinkIndex;
                trace.TransitionStepBefore = rawStep * normalScale;
                trace.TransitionStepAfter = achievableStep * normalScale;
            }
        }
        return result;
    }

    void ProjectChainDirections(FKMAppendageChainState& state, bool bSeedFromFree, bool bCurvatureRepair = false)
    {
        // Rebuild from the fixed root with exact link lengths. Use the free
        // directions for the seed, and the relaxed positions for the final pass.
        // Both passes recheck local planes on the sphere of reachable endpoints.
        state.Positions[0] = state.DesiredPositions[0];
        if (bSeedFromFree == false && state.Trace.bIsSampling == true)
        {
            state.Trace.InfeasibleLinks = 0;
            state.Trace.DampedLinks = 0;
            if (bCurvatureRepair == false)
            {
                state.Trace.TransitionDampedLinks = 0;
                state.Trace.MaxTransitionReduction = 0.0;
                for (FKMAppendageTraceLink& trace : state.Trace.Links)
                {
                    trace.bIsTransitionDamped = false;
                    trace.TransitionSourceLink = INDEX_NONE;
                    trace.TransitionStepBefore = 0.0;
                    trace.TransitionStepAfter = 0.0;
                }
            }
        }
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

            FAppendageDirectionCaps caps;
            if (bLimitBend == true)
            {
                caps.Add(FAppendageDirectionCap{previousDirection, state.BendCosines[linkIndex - 1], true});
            }

            // Soft memory only steers the target. It cannot override a hard
            // contact or the adjacent-link angular constraint.
            for (const FKMAppendageContactPlane& plane : state.ContactPlanes)
            {
                if (plane.bIsHard == false &&
                    AffectsPoint(plane, linkIndex + 1, start + direction * length) == true)
                {
                    const double required = -FVector::DotProduct(start - plane.Point, plane.Normal) / length;
                    if (FVector::DotProduct(direction, plane.Normal) < required)
                    {
                        direction = BlendDirection(direction,
                            CapBoundary(plane.Normal, required, direction, seed), plane.Strength * 0.35);
                    }
                }
            }
            if (bCurvatureRepair == false)
            {
                direction = DampenSurfaceDirection(state, linkIndex, start, direction, fallback, length, bSeedFromFree == false);
                // The final projection applies the temporal filter once. Seed
                // generation and curvature trials must not repeatedly damp it.
                if (bSeedFromFree == false)
                {
                    direction = DampenTransitionDirection(state, linkIndex, start, direction, length, true);
                }
            }
            AddLookAheadCaps(state, linkIndex, start, direction, caps, bCurvatureRepair);
            // Re-evaluate the patch after correction, so entering a second
            // nearby patch adds a cap without losing the earlier constraint.
            TArray<int32, TInlineAllocator<24>> included;
            bool bInfeasible = false;
            const FVector target = direction;
            for (int32 pass = 0; pass < FinalDirectionIterations; ++pass)
            {
                bool bAdded = false;
                for (int32 planeIndex = 0; planeIndex < state.ContactPlanes.Num(); ++planeIndex)
                {
                    const FKMAppendageContactPlane& plane = state.ContactPlanes[planeIndex];
                    if (plane.bIsHard == true && included.Contains(planeIndex) == false &&
                        (AffectsPoint(plane, linkIndex + 1, start + direction * length) == true ||
                            AffectsPoint(plane, linkIndex, start) == true))
                    {
                        included.Add(planeIndex);
                        AddPlaneCap(caps, start, length, plane);
                        bAdded = true;
                    }
                }
                if (pass > 0 && bAdded == false)
                {
                    break;
                }
                direction = SolveDirectionCaps(caps, target, seed, bInfeasible);
            }
            if (bSeedFromFree == false && bInfeasible == true && state.Trace.bIsSampling == true)
            {
                ++state.Trace.InfeasibleLinks;
            }

            state.Positions[linkIndex + 1] = start + direction * length;
            previousDirection = direction;
        }
    }

    struct FAppendageCurvatureQuality
    {
        double PlaneDepth = 0.0;
        double TotalPlaneDepth = 0.0;
        int32 PlaneViolationCount = 0;
        double BendOverflow = 0.0;
        double MaxBend = 0.0;
        double Roughness = 0.0;
        int32 PeakJoint = INDEX_NONE;
        bool bHasHardContact = false;
    };

    FAppendageCurvatureQuality MeasureCurvatureQuality(const FKMAppendageChainState& state)
    {
        FAppendageCurvatureQuality result;
        double previousAngle = 0.0;
        FVector previousTurn = FVector::ZeroVector;
        for (int32 index = 1; index < state.Positions.Num(); ++index)
        {
            double pointDepth = 0.0;
            for (const FKMAppendageContactPlane& plane : state.ContactPlanes)
            {
                if (plane.bIsHard == true && AffectsPoint(plane, index, state.Positions[index]) == true)
                {
                    result.bHasHardContact = true;
                    pointDepth = FMath::Max(pointDepth,
                        -FVector::DotProduct(state.Positions[index] - plane.Point, plane.Normal));
                }
            }
            result.PlaneDepth = FMath::Max(result.PlaneDepth, pointDepth);
            result.TotalPlaneDepth += pointDepth;
            result.PlaneViolationCount += pointDepth > 0.01 ? 1 : 0;
            if (index >= state.Lengths.Num() || state.ContactInfluences[index] <= 0.01 ||
                state.Lengths[index - 1] <= UE_SMALL_NUMBER || state.Lengths[index] <= UE_SMALL_NUMBER)
            {
                previousAngle = 0.0;
                previousTurn = FVector::ZeroVector;
                continue;
            }
            const FVector first = (state.Positions[index] - state.Positions[index - 1]).GetSafeNormal();
            const FVector second = (state.Positions[index + 1] - state.Positions[index]).GetSafeNormal();
            const double angle = FMath::RadiansToDegrees(FMath::Acos(
                FMath::Clamp(FVector::DotProduct(first, second), -1.0, 1.0)));
            const double limit = FMath::RadiansToDegrees(FMath::Acos(FMath::Clamp(state.BendCosines[index - 1], -1.0, 1.0)));
            const FVector turn = FVector::CrossProduct(first, second).GetSafeNormal() * angle;
            result.Roughness += (turn - previousTurn).SizeSquared() +
                0.10 * FMath::Square(angle - previousAngle);
            previousAngle = angle;
            previousTurn = turn;
            result.BendOverflow = FMath::Max(result.BendOverflow, angle - limit);
            if (angle > result.MaxBend)
            {
                result.MaxBend = angle;
                result.PeakJoint = index;
            }
        }
        result.Roughness += previousTurn.SizeSquared();
        return result;
    }

    bool IsBetterCurvature(const FAppendageCurvatureQuality& candidate,
        const FAppendageCurvatureQuality& best)
    {
        // Never exchange a smoother shape for additional penetration or bend overflow.
        if (candidate.PlaneDepth > best.PlaneDepth + 0.001 ||
            candidate.TotalPlaneDepth > best.TotalPlaneDepth + 0.001 ||
            candidate.PlaneViolationCount > best.PlaneViolationCount ||
            candidate.BendOverflow > best.BendOverflow + 0.05)
        {
            return false;
        }
        if (candidate.PlaneDepth + 0.001 < best.PlaneDepth ||
            candidate.BendOverflow + 0.05 < best.BendOverflow)
        {
            return true;
        }
        return candidate.MaxBend + 0.05 < best.MaxBend ||
            (candidate.MaxBend <= best.MaxBend + 0.05 &&
                candidate.Roughness < best.Roughness * 0.95);
    }

    // Backward repair: redistribute the strongest turn into the preceding
    // links, then project the entire candidate from the immutable root.
    // Only commit a candidate that passes hard-plane and curvature scoring.
    bool RefineContactCurvature(FKMAppendageChainState& state)
    {
        if (state.bIsCurvatureDistributionEnabled == false || state.Lengths.Num() < 3 ||
            state.ContactPlanes.IsEmpty() == true)
        {
            return false;
        }
        FAppendageCurvatureQuality best = MeasureCurvatureQuality(state);
        if (best.bHasHardContact == false || best.PeakJoint == INDEX_NONE || best.MaxBend < CurvatureTriggerDegrees)
        {
            return false;
        }
        if (state.Trace.bIsSampling == true && state.Trace.CurvatureAttempts == 0)
        {
            state.Trace.CurvatureBeforeDegrees = best.MaxBend;
        }
        bool bChanged = false;
        // Bounded work: at most six additional direction projections per call.
        for (int32 iteration = 0; iteration < 2; ++iteration)
        {
            const TArray<FVector> original = state.Positions;
            const FAppendageCurvatureQuality initial = best;
            TArray<FVector> accepted = original;
            const int32 joint = initial.PeakJoint;
            const int32 first = FMath::Max(0, joint - CurvatureRepairLinks);
            const FVector outgoing = (original[joint + 1] - original[joint]).GetSafeNormal();
            bool bAccepted = false;
            const int32 savedDamped = state.Trace.DampedLinks;
            const int32 savedInfeasible = state.Trace.InfeasibleLinks;
            int32 bestInfeasible = savedInfeasible;
            for (int32 trial = 0; trial < 3; ++trial)
            {
                const double strength = 0.25 * (trial + 1);
                state.Positions = original;
                for (int32 linkIndex = 0; linkIndex < state.Lengths.Num(); ++linkIndex)
                {
                    const FVector old = (original[linkIndex + 1] - original[linkIndex]).GetSafeNormal();
                    FVector direction = old;
                    if (linkIndex >= first && linkIndex < joint)
                    {
                        const double weight = static_cast<double>(linkIndex - first + 1) /
                            static_cast<double>(joint - first);
                        direction = BlendDirection(old, outgoing, strength * weight);
                    }
                    state.Positions[linkIndex + 1] = state.Positions[linkIndex] +
                        direction * state.Lengths[linkIndex];
                }
                ProjectChainDirections(state, false, true);
                const FAppendageCurvatureQuality candidate = MeasureCurvatureQuality(state);
                if (state.Trace.bIsSampling == true)
                {
                    ++state.Trace.CurvatureAttempts;
                }
                if (IsBetterCurvature(candidate, best) == true)
                {
                    best = candidate;
                    accepted = state.Positions;
                    bestInfeasible = state.Trace.InfeasibleLinks;
                    bAccepted = true;
                }
                else if (state.Trace.bIsSampling == true)
                {
                    ++state.Trace.CurvatureRejected;
                }
            }
            state.Positions = accepted;
            state.Trace.DampedLinks = savedDamped;
            state.Trace.InfeasibleLinks = bestInfeasible;
            if (bAccepted == false)
            {
                break;
            }
            bChanged = true;
            if (state.Trace.bIsSampling == true)
            {
                ++state.Trace.CurvatureAccepted;
            }
            if (best.MaxBend < CurvatureTriggerDegrees)
            {
                break;
            }
        }
        if (state.Trace.bIsSampling == true)
        {
            state.Trace.CurvatureAfterDegrees = best.MaxBend;
        }
        return bChanged;
    }

    void MeasurePlaneViolations(FKMAppendageChainState& state)
    {
        if (state.Trace.bIsSampling == false)
        {
            return;
        }
        state.Trace.PlaneViolationLinks = 0;
        state.Trace.MaxPlaneViolation = 0.0;
        for (int32 index = 1; index < state.Positions.Num(); ++index)
        {
            double violation = 0.0;
            for (const FKMAppendageContactPlane& plane : state.ContactPlanes)
            {
                if (plane.bIsHard == true && AffectsPoint(plane, index, state.Positions[index]) == true)
                {
                    violation = FMath::Max(violation, -FVector::DotProduct(
                        state.Positions[index] - plane.Point, plane.Normal));
                }
            }
            state.Trace.PlaneViolationLinks += violation > 0.01 ? 1 : 0;
            state.Trace.MaxPlaneViolation = FMath::Max(state.Trace.MaxPlaneViolation, violation);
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
        if (state.Trace.bIsSampling == true)
        {
            ++state.Trace.SolverPasses;
            if (state.Trace.SeedPositions.IsEmpty() == true)
            {
                state.Trace.SeedPositions = state.Positions;
            }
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
        if (state.Trace.bIsSampling == true)
        {
            state.Trace.RelaxedPositions = state.Positions;
        }
        ProjectChainDirections(state, false);
        RefineContactCurvature(state);
        if (state.Trace.bIsSampling == true)
        {
            state.Trace.SolverPositions = state.Positions;
        }
    }

    FKMAppendageTraceLink* GetTraceLink(FKMAppendageChainState& state, int32 linkIndex)
    {
        return state.Trace.bIsSampling == true && state.Trace.Links.IsValidIndex(linkIndex) == true ?
            &state.Trace.Links[linkIndex] : nullptr;
    }

    void RecordTraceSweep(FKMAppendageTraceLink* trace, EKMAppendageTraceStage stage,
        const FVector& start, const FVector& end, bool bHit, const FHitResult& hit)
    {
        if (trace == nullptr)
        {
            return;
        }
        const int32 stageIndex = static_cast<int32>(stage);
        if (stageIndex < 0 || stageIndex >= static_cast<int32>(EKMAppendageTraceStage::Count))
        {
            return;
        }
        FKMAppendageTraceSweep& sweep = trace->Sweeps[stageIndex];
        ++sweep.Tests;
        sweep.bIsLastHit = bHit;
        sweep.LastStartWorld = start;
        sweep.LastEndWorld = end;
        if (bHit == false)
        {
            return;
        }

        ++sweep.Hits;
        sweep.InitialOverlaps += hit.bStartPenetrating == true ? 1 : 0;
        sweep.bIsHitInitialOverlap = hit.bStartPenetrating;
        sweep.HitStartWorld = start;
        sweep.HitEndWorld = end;
        sweep.HitLocationWorld = static_cast<FVector>(hit.Location);
        sweep.ImpactPointWorld = static_cast<FVector>(hit.ImpactPoint);
        sweep.NormalWorld = static_cast<FVector>(hit.Normal);
        sweep.ImpactNormalWorld = static_cast<FVector>(hit.ImpactNormal);
        sweep.HitTime = static_cast<double>(hit.Time);
        sweep.PenetrationDepth = static_cast<double>(hit.PenetrationDepth);
        const UPrimitiveComponent* component = hit.GetComponent();
        sweep.ObjectType = component != nullptr ? static_cast<int32>(component->GetCollisionObjectType()) : INDEX_NONE;
        sweep.Collider = component != nullptr ? component->GetPathName() : FString(TEXT("None"));
        sweep.Collider.ReplaceInline(TEXT("|"), TEXT("_"));
        sweep.Collider.ReplaceInline(TEXT("\n"), TEXT("_"));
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
            bool bTraceComplex, bool bDrawDebug, bool bWorldDynamic = false)
            : World(mesh.GetWorld())
            , Params(SCENE_QUERY_STAT(KMAppendage), bTraceComplex, mesh.GetOwner())
            , Shape(FCollisionShape::MakeSphere(FMath::Max(0.1f, radius)))
            , bIsDebug(bDrawDebug)
        {
            check(IsInGameThread());
            Params.bFindInitialOverlaps = true;
            Objects.AddObjectTypesToQuery(ECC_WorldStatic);
            if (bWorldDynamic == true)
            {
                Objects.AddObjectTypesToQuery(ECC_WorldDynamic);
            }
        }

        bool Sweep(const FVector& start, const FVector& end, FHitResult& hit,
            FKMAppendageTraceLink* trace = nullptr,
            EKMAppendageTraceStage stage = EKMAppendageTraceStage::Count) const
        {
            check(IsInGameThread());
            if (World == nullptr || FVector::DistSquared(start, end) <= UE_SMALL_NUMBER)
            {
                return false;
            }
            const bool bHit = World->SweepSingleByObjectType(
                hit, start, end, FQuat::Identity, Objects, Shape, Params);

            RecordTraceSweep(trace, stage, start, end, bHit, hit);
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

    void SampleRelaxGround(const FAppendageSceneQuery& query, FKMAppendageChainState& state,
        const FTransform& meshWorld)
    {
        FKMAppendageRelaxGroundSample& sample = state.RelaxGroundSample;
        sample = FKMAppendageRelaxGroundSample{};
        const FKMAppendageRelaxGroundRequest& request = state.RelaxGroundRequest;
        if (request.bIsValid == false || request.ChainLength <= UE_SMALL_NUMBER)
        {
            return;
        }

        FAppendageExplorationFrame frame;
        frame.Forward = request.Forward;
        frame.Outward = request.Outward;
        frame.Up = request.Up;
        const FVector upWorld = meshWorld.TransformVector(frame.Up).GetSafeNormal();
        if (upWorld.IsNearlyZero())
        {
            return;
        }
        // Try the intended forward/lateral sampling position first. A deeper
        // floor may be reachable only closer to the head: shorten the reach,
        // not the antenna. Only the first reachable surface is used.
        constexpr double reachScales[] = {1.0, 0.78, 0.56, 0.36, 0.18};
        FKMAppendageTraceLink* trace = GetTraceLink(state, state.Links.Num() - 1);
        for (const double scale : reachScales)
        {
            const double forward = FMath::Clamp(request.Target.X * scale, 0.065, 0.87);
            const double lateral = FMath::Clamp(request.Target.Y * scale, 0.025, MaxProbeLateral);
            const FVector horizontal = request.Anchor +
                (frame.Forward * forward + frame.Outward * lateral) * request.ChainLength;
            const FVector start = meshWorld.TransformPosition(horizontal + frame.Up * request.ChainLength * 0.15);
            const FVector end = meshWorld.TransformPosition(horizontal - frame.Up * request.ChainLength * 1.03);
            FHitResult hit;
            if (query.Sweep(start, end, hit, trace, EKMAppendageTraceStage::RelaxGround) == false ||
                hit.bStartPenetrating == true)
            {
                continue;
            }
            const FVector normal = hit.ImpactNormal.GetSafeNormal();
            if (FVector::DotProduct(normal, upWorld) < 0.35)
            {
                continue;
            }
            const FVector point = hit.Location; // sphere center, not the impact point
            const FVector target = RelaxFrameCoordinates(frame,
                meshWorld.InverseTransformPosition(point) - request.Anchor) / request.ChainLength;
            if (IsRelaxGroundReachable(target) == false)
            {
                continue;
            }
            sample.bIsValid = true;
            sample.Cycle = request.Cycle;
            sample.PointWorld = point;
            sample.NormalWorld = normal;
            break;
        }
    }

    void ClearActiveContacts(FKMAppendageChainState& state)
    {
        for (FKMAppendageLinkState& link : state.Links)
        {
            link.VisibleContact.bIsActive = false;
            link.DesiredContact.bIsActive = false;
            link.MotionContact.bIsActive = false;
            link.SupportContact.bIsActive = false;
        }
    }

    bool AreConflictingSides(const FKMAppendageContactPlane& candidate,
        const FKMAppendageContactPlane& reference, double radius)
    {
        if (candidate.ColliderId == 0 || candidate.ColliderId != reference.ColliderId ||
            FMath::Abs(candidate.LinkIndex - reference.LinkIndex) > SideNeighborLinks ||
            FVector::DotProduct(candidate.NormalWorld, reference.NormalWorld) > -0.98)
        {
            return false;
        }

        const FVector offset = candidate.PointWorld - reference.PointWorld;
        const double separation = FVector::DotProduct(offset, reference.NormalWorld);
        const double patch = FMath::Min(candidate.PatchRadiusWorld, reference.PatchRadiusWorld);
        // Only contradictory half-spaces on nearby parallel faces. Do not
        // conflate different walls, a corner, or a valid open corridor.
        const double maxDepth = FMath::Max(2.0 * radius + 2.0 * ContactSkinWorld + 2.0, patch * 0.5);
        return separation < -0.05 && separation >= -maxDepth &&
            FVector::VectorPlaneProject(offset, reference.NormalWorld).SizeSquared() <= FMath::Square(patch);
    }

    bool PreferReferenceSide(const FKMAppendageContactPlane& candidate,
        const FKMAppendageContactPlane& reference, const FVector& rootWorld, double radius)
    {
        if (AreConflictingSides(candidate, reference, radius) == false)
        {
            return false;
        }
        const double candidateSide = FVector::DotProduct(rootWorld - candidate.PointWorld, candidate.NormalWorld);
        const double referenceSide = FVector::DotProduct(rootWorld - reference.PointWorld, reference.NormalWorld);

        // When the attachment has genuinely moved to the other side, it
        // wins over memory. Near the surface, trust a known entry face over
        // a depenetration normal produced from a point already inside.
        if (candidateSide > ContactSkinWorld && referenceSide < -ContactSkinWorld)
        {
            return false;
        }
        if (referenceSide > ContactSkinWorld && candidateSide < -ContactSkinWorld)
        {
            // A fresh clean hit far along a wrapping chain is not by itself
            // an overlap; only reorient it if the competing patch is local.
            return true;
        }
        return candidate.bIsInitialOverlap == true &&
            (reference.bIsInitialOverlap == false || reference.bIsSideCorrected == true);
    }

    void ReorientPlane(FKMAppendageContactPlane& plane, const FKMAppendageContactPlane& reference,
        const FTransform& meshWorld)
    {
        // Move the sample onto the trusted sphere-center plane. Preserve its
        // tangential position so distal contact patches remain local.
        const double oldScale = (meshWorld.GetRotation().UnrotateVector(plane.NormalWorld) *
            meshWorld.GetScale3D()).Size();
        const double supportGapWorld = plane.SupportGap * oldScale;
        plane.PointWorld += reference.NormalWorld *
            FVector::DotProduct(reference.PointWorld - plane.PointWorld, reference.NormalWorld);
        plane.NormalWorld = reference.NormalWorld;
        plane.Point = meshWorld.InverseTransformPosition(plane.PointWorld);
        plane.Normal = (meshWorld.GetRotation().UnrotateVector(plane.NormalWorld) *
            meshWorld.GetScale3D()).GetSafeNormal();
        const double newScale = (meshWorld.GetRotation().UnrotateVector(plane.NormalWorld) *
            meshWorld.GetScale3D()).Size();
        plane.SupportGap = supportGapWorld / FMath::Max(newScale, static_cast<double>(UE_SMALL_NUMBER));
        plane.bIsSideCorrected = true;
    }

    int32 ResolveContactSides(FKMAppendageChainState& state, const FTransform& meshWorld,
        double radius, double deltaTime, bool bCollisionEnabled)
    {
        for (int32 index = state.SideLocks.Num() - 1; index >= 0; --index)
        {
            FKMAppendageContactPlane& lock = state.SideLocks[index];
            lock.AgeSeconds += deltaTime;
            if (lock.AgeSeconds > SideLockSeconds || bCollisionEnabled == false)
            {
                state.SideLocks.RemoveAt(index);
            }
        }
        if (bCollisionEnabled == false || state.ContactPlanes.IsEmpty() == true)
        {
            return 0;
        }

        const FVector rootWorld = meshWorld.TransformPosition(state.DesiredPositions[0]);
        int32 corrected = 0;
        // Contacts were collected in root-to-tip order. An accepted upstream
        // plane can carry the entry side along the chain even when distal
        // links were already on the wrong side at the time of the query.
        for (int32 index = 0; index < state.ContactPlanes.Num(); ++index)
        {
            FKMAppendageContactPlane& plane = state.ContactPlanes[index];
            if (plane.ColliderId == 0 || plane.bIsDynamic == true)
            {
                continue;
            }
            const FKMAppendageContactPlane* best = nullptr;
            double bestScore = -1.e30;
            const auto consider = [&](const FKMAppendageContactPlane& candidate, bool bMemory)
            {
                if (candidate.bIsDynamic == true ||
                    PreferReferenceSide(plane, candidate, rootWorld, radius) == false)
                {
                    return;
                }
                const double rootSide = FVector::DotProduct(rootWorld - candidate.PointWorld, candidate.NormalWorld);
                const double score = (rootSide > ContactSkinWorld ? 1000.0 : 0.0) +
                    (candidate.bIsInitialOverlap == false || candidate.bIsSideCorrected == true ? 100.0 : 0.0) +
                    (candidate.bIsHard == true ? 20.0 : 0.0) + (bMemory ? 5.0 : 0.0) -
                    5.0 * FMath::Abs(candidate.LinkIndex - plane.LinkIndex) -
                    0.01 * FVector::Distance(candidate.PointWorld, plane.PointWorld);
                if (score > bestScore)
                {
                    best = &candidate;
                    bestScore = score;
                }
            };
            for (const FKMAppendageContactPlane& lock : state.SideLocks)
            {
                consider(lock, true);
            }
            for (int32 other = 0; other < state.ContactPlanes.Num(); ++other)
            {
                if (other != index)
                {
                    const FKMAppendageContactPlane& candidate = state.ContactPlanes[other];
                    // Prefer reliable current crossings or already oriented
                    // upstream contacts; raw downstream overlaps are not a lock.
                    if (candidate.bIsHard == true &&
                        (candidate.bIsInitialOverlap == false || candidate.bIsSideCorrected == true ||
                            other < index))
                    {
                        consider(candidate, false);
                    }
                }
            }
            if (best != nullptr)
            {
                ReorientPlane(plane, *best, meshWorld);
                ++corrected;
            }
        }

        // Do not let raw initial-overlap normals create a lasting lock.
        for (const FKMAppendageContactPlane& plane : state.ContactPlanes)
        {
            if (plane.bIsHard == false || plane.ColliderId == 0 || plane.bIsDynamic == true ||
                (plane.bIsInitialOverlap == true && plane.bIsSideCorrected == false))
            {
                continue;
            }
            bool bUpdated = false;
            for (FKMAppendageContactPlane& lock : state.SideLocks)
            {
                if (lock.ColliderId == plane.ColliderId && lock.LinkIndex == plane.LinkIndex &&
                    FVector::DotProduct(lock.NormalWorld, plane.NormalWorld) > 0.98 &&
                    FVector::DistSquared(lock.PointWorld, plane.PointWorld) <= FMath::Square(plane.PatchRadiusWorld))
                {
                    lock = plane;
                    lock.AgeSeconds = 0.0;
                    bUpdated = true;
                    break;
                }
            }
            if (bUpdated == false)
            {
                if (state.SideLocks.Num() >= MaxSideLocks)
                {
                    state.SideLocks.RemoveAt(0);
                }
                state.SideLocks.Add(plane);
            }
        }
        return corrected;
    }

    void BuildContactPlanes(FKMAppendageChainState& state, const FTransform& meshWorld,
        bool bCollisionEnabled, double deltaTime, bool bWorldDynamic = false, double radius = 1.0)
    {
        state.ContactPlanes.Reset();
        if (deltaTime > UE_SMALL_NUMBER)
        {
            state.ContactFrameSeconds = deltaTime;
        }
        state.PreviousSurfacePoints.Reset();
        if (state.bHasPose == true && state.PreviousWorldPositions.Num() == state.Positions.Num())
        {
            state.PreviousSurfacePoints.Reserve(state.PreviousWorldPositions.Num());
            for (const FVector& worldPoint : state.PreviousWorldPositions)
            {
                state.PreviousSurfacePoints.Add(meshWorld.InverseTransformPosition(worldPoint));
            }
        }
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
            CollectContactPlane(state, link.VisibleContact, linkIndex, meshWorld, bCollisionEnabled, deltaTime, bWorldDynamic);
            CollectContactPlane(state, link.DesiredContact, linkIndex, meshWorld, bCollisionEnabled, deltaTime, bWorldDynamic);
            CollectContactPlane(state, link.MotionContact, linkIndex, meshWorld, bCollisionEnabled, deltaTime, bWorldDynamic);
            if (state.bIsPersistentContactEnabled == true)
            {
                CollectContactPlane(state, link.SupportContact, linkIndex, meshWorld, bCollisionEnabled, deltaTime, bWorldDynamic);
            }
            else
            {
                link.SupportContact = FKMAppendageContactState{};
            }
        }

        const int32 sideCorrected = ResolveContactSides(state, meshWorld, radius, deltaTime, bCollisionEnabled);

        // Merge redundant samples on the same link before projecting them.
        // Keep the stricter hard plane; never replace a current hit with memory.
        int32 merged = 0;
        int32 suppressed = 0;
        for (int32 index = 0; index < state.ContactPlanes.Num(); ++index)
        {
            for (int32 other = state.ContactPlanes.Num() - 1; other > index; --other)
            {
                FKMAppendageContactPlane& first = state.ContactPlanes[index];
                const FKMAppendageContactPlane& second = state.ContactPlanes[other];
                const double offset = FVector::DotProduct(second.Point - first.Point, first.Normal);
                if (first.LinkIndex == second.LinkIndex && first.ColliderId == second.ColliderId &&
                    FVector::DotProduct(first.Normal, second.Normal) > 0.995 &&
                    FMath::Abs(offset) < 0.25 &&
                    FVector::DistSquared(first.Point, second.Point) < first.PatchRadiusSquared * 0.25)
                {
                    const bool bKeepSupport =
                        (first.bIsSupport == true && first.bIsHard == true) ||
                        (second.bIsSupport == true && second.bIsHard == true);
                    if ((second.bIsHard == true && first.bIsHard == false) ||
                        (second.bIsHard == first.bIsHard &&
                            (second.Strength > first.Strength || (second.Strength == first.Strength && offset > 0.0))))
                    {
                        first = second;
                    }
                    first.bIsSupport = first.bIsSupport || bKeepSupport;
                    state.ContactPlanes.RemoveAt(other);
                    ++merged;
                }
            }
        }
        // Discard only stale opposing planes near a real contact. Two current
        // opposing planes may describe a valid corridor and must both survive.
        for (int32 index = state.ContactPlanes.Num() - 1; index >= 0; --index)
        {
            const FKMAppendageContactPlane& soft = state.ContactPlanes[index];
            if (soft.bIsHard == true)
            {
                continue;
            }
            bool bSuppress = false;
            for (const FKMAppendageContactPlane& hard : state.ContactPlanes)
            {
                if (hard.bIsHard == true &&
                    FMath::Abs(hard.LinkIndex - soft.LinkIndex) <= ContactNeighborLinks &&
                    FVector::DotProduct(hard.Normal, soft.Normal) < -0.5 &&
                    FVector::DistSquared(hard.Point, soft.Point) <=
                        FMath::Max(hard.PatchRadiusSquared, soft.PatchRadiusSquared))
                {
                    bSuppress = true;
                    break;
                }
            }
            if (bSuppress == true)
            {
                state.ContactPlanes.RemoveAt(index);
                ++suppressed;
            }
        }

        // Rebuild influences from retained planes only.
        for (const FKMAppendageContactPlane& plane : state.ContactPlanes)
        {
            const int32 first = FMath::Max(0, plane.LinkIndex - SmoothNeighborLinks);
            const int32 last = FMath::Min(state.Positions.Num() - 1,
                plane.LinkIndex + 1 + SmoothNeighborLinks);
            for (int32 index = first; index <= last; ++index)
            {
                const int32 distance = FMath::Max(0, FMath::Max(plane.LinkIndex - index,
                    index - plane.LinkIndex - 1));
                const double falloff = 1.0 - static_cast<double>(distance) / (SmoothNeighborLinks + 1);
                state.ContactInfluences[index] = FMath::Max(state.ContactInfluences[index],
                    plane.Strength * falloff);
            }
        }

        if (state.Trace.bIsSampling == true)
        {
            state.Trace.SideCorrectedPlanes += sideCorrected;
            state.Trace.SideLockCount = state.SideLocks.Num();
            state.Trace.HardPlanes = 0;
            state.Trace.SupportedLinks = 0;
            for (const FKMAppendageLinkState& link : state.Links)
            {
                state.Trace.SupportedLinks += link.SupportContact.bIsActive == true ? 1 : 0;
            }
            for (const FKMAppendageContactPlane& plane : state.ContactPlanes)
            {
                state.Trace.HardPlanes += plane.bIsHard == true ? 1 : 0;
            }
            state.Trace.MergedPlanes += merged;
            state.Trace.SuppressedPlanes += suppressed;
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
        outPlane.PointWorld = contact.PointWorld;
        outPlane.NormalWorld = contact.NormalWorld;
        outPlane.ColliderId = contact.ColliderId;
        outPlane.bIsInitialOverlap = contact.bIsInitialOverlap;
        outPlane.bIsDynamic = contact.bIsDynamic;
        outPlane.bIsSupport = contact.bIsSupport;
        outPlane.Weight = 1.0;
        outPlane.Strength = 1.0;
        outPlane.bIsHard = true;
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
        const FKMAppendageContactState* motionContact = nullptr,
        FKMAppendageTraceLink* trace = nullptr,
        EKMAppendageTraceStage stage = EKMAppendageTraceStage::Count,
        const FVector& bendAxis = FVector::ZeroVector, double bendCosine = -1.0,
        const FKMAppendageChainState* chain = nullptr, int32 linkIndex = INDEX_NONE)
    {
        TArray<FKMAppendageContactPlane, TInlineAllocator<MaxLinkQueryAttempts + 1>> planes;
        const auto orient = [&](FKMAppendageContactPlane& plane)
        {
            plane.LinkIndex = linkIndex;
            plane.PatchRadiusWorld = FMath::Max(
                meshWorld.TransformVector(direction * length).Size() * PatchLengthMultiplier, 2.0);
            const FVector rootWorld = chain != nullptr ?
                meshWorld.TransformPosition(chain->DesiredPositions[0]) : meshWorld.TransformPosition(start);
            const auto tryReference = [&](const FKMAppendageContactPlane& reference)
            {
                if (plane.bIsDynamic == false && reference.bIsDynamic == false &&
                    PreferReferenceSide(plane, reference, rootWorld, query.Shape.GetSphereRadius()) == true)
                {
                    ReorientPlane(plane, reference, meshWorld);
                }
            };
            if (chain != nullptr)
            {
                for (const FKMAppendageContactPlane& lock : chain->SideLocks)
                {
                    tryReference(lock);
                }
                for (const FKMAppendageContactPlane& reference : chain->ContactPlanes)
                {
                    if (reference.bIsHard == true &&
                        (reference.bIsInitialOverlap == false || reference.bIsSideCorrected == true))
                    {
                        tryReference(reference);
                    }
                }
            }
            for (const FKMAppendageContactPlane& reference : planes)
            {
                tryReference(reference);
            }
        };
        if (motionContact != nullptr)
        {
            FKMAppendageContactPlane motionPlane;
            if (MakeHardPlane(*motionContact, meshWorld, motionPlane) == true)
            {
                orient(motionPlane);
                planes.Add(motionPlane);
                direction = ProjectStableDirection(direction, start, length, motionPlane, preferred);
            }
        }

        const FVector target = direction;
        const auto solve = [&]()
        {
            FAppendageDirectionCaps caps;
            if (bendAxis.IsNearlyZero() == false && bendCosine > -1.0)
            {
                caps.Add(FAppendageDirectionCap{bendAxis, bendCosine, true});
            }
            for (const FKMAppendageContactPlane& plane : planes)
            {
                AddPlaneCap(caps, start, length, plane);
            }
            bool bInfeasible = false;
            direction = SolveDirectionCaps(caps, target, preferred, bInfeasible);
        };
        solve();

        const FVector startWorld = meshWorld.TransformPosition(start);
        for (int32 attempt = 0; attempt < MaxLinkQueryAttempts; ++attempt)
        {
            FHitResult hit;
            const FVector endWorld = meshWorld.TransformPosition(start + direction * length);
            if (query.Sweep(startWorld, endWorld, hit, trace, stage) == false)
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

            orient(plane);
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
            solve();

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
            meshWorld.TransformPosition(start + direction * length), finalHit, trace, stage);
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
        const FVector& candidate, double chainLengthWorld, EKMAppendageTraceStage stage)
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
        if (query.Sweep(previous, candidateWorld, hit, GetTraceLink(state, linkIndex), stage) == true && hit.bStartPenetrating == false)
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
                    meshWorld.TransformPosition(start + freeDirection * length), desiredHit,
                    GetTraceLink(state, linkIndex), EKMAppendageTraceStage::SeedDesired) == true)
                {
                    RecordContact(link.DesiredContact, desiredHit, startWorld);
                }
            }

            FVector direction = preferred;
            CollectMotionContact(query, meshWorld, state, linkIndex, start, start + direction * length,
                FMath::Max(1.0, chainLengthWorld), EKMAppendageTraceStage::SeedMotion);

            bool bInitialOverlap = false;
            ResolveCurrentLink(query, meshWorld, start, length, preferred, link.VisibleContact,
                direction, bInitialOverlap, &link.MotionContact,
                GetTraceLink(state, linkIndex), EKMAppendageTraceStage::SeedResolve,
                FVector::ZeroVector, -1.0, &state, linkIndex);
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
            if (query.Sweep(startWorld, endWorld, hit,
                GetTraceLink(state, linkIndex), EKMAppendageTraceStage::SolverRecheck) == true)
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
                FMath::Max(1.0, chainLengthWorld), EKMAppendageTraceStage::FinalMotion);
            bool bInitialOverlap = false;
            const bool bClear = ResolveCurrentLink(query, meshWorld, start, length, preferred,
                link.VisibleContact, direction, bInitialOverlap, &link.MotionContact,
                GetTraceLink(state, linkIndex), EKMAppendageTraceStage::FinalResolve,
                linkIndex > 0 && state.ContactInfluences[linkIndex] > 0.01 ?
                    (start - state.Positions[linkIndex - 1]).GetSafeNormal() : FVector::ZeroVector,
                linkIndex > 0 ? state.BendCosines[linkIndex - 1] : -1.0, &state, linkIndex);
            state.UnresolvedLinks += bClear == false ? 1 : 0;
            state.InitialOverlapLinks += bInitialOverlap == true ? 1 : 0;
            state.Positions[linkIndex + 1] = start + direction * length;
        }
        // The live collision pass can reintroduce a sharp turn. Recheck every
        // candidate segment against real scene geometry before committing it.
        if (state.UnresolvedLinks == 0 && state.bIsCurvatureDistributionEnabled == true)
        {
            const TArray<FVector> validated = state.Positions;
            const int32 validatedInfeasible = state.Trace.InfeasibleLinks;
            const int32 validatedAccepted = state.Trace.CurvatureAccepted;
            if (RefineContactCurvature(state) == true)
            {
                bool bClear = true;
                for (int32 linkIndex = 0; linkIndex < state.Lengths.Num(); ++linkIndex)
                {
                    if (state.Lengths[linkIndex] <= UE_SMALL_NUMBER)
                    {
                        continue;
                    }
                    FHitResult hit;
                    if (query.Sweep(meshWorld.TransformPosition(state.Positions[linkIndex]),
                        meshWorld.TransformPosition(state.Positions[linkIndex + 1]), hit,
                        GetTraceLink(state, linkIndex), EKMAppendageTraceStage::CurvatureRecheck) == true)
                    {
                        bClear = false;
                        break;
                    }
                }
                if (bClear == false)
                {
                    state.Positions = validated;
                    state.Trace.InfeasibleLinks = validatedInfeasible;
                    state.Trace.CurvatureAccepted = validatedAccepted;
                    if (state.Trace.bIsSampling == true)
                    {
                        ++state.Trace.CurvatureSceneRejected;
                        state.Trace.CurvatureAfterDegrees = MeasureCurvatureQuality(state).MaxBend;
                    }
                }
            }
        }

    }


    FVector CacheLead(const FKMAppendageChainState& state, const FTransform& meshWorld)
    {
        const FVector movement = meshWorld.GetLocation() - state.PreviousMeshWorld.GetLocation();
        const double length = movement.Size();
        // Avoid extrapolating teleports; ordinary movement is capped to 25 cm.
        if (length <= 0.05 || length > 2.0 * MaxCacheLeadWorld)
        {
            return FVector::ZeroVector;
        }
        return movement * FMath::Min(1.0, MaxCacheLeadWorld / length);
    }

    void SampleCachedMotion(const FAppendageSceneQuery& query, FKMAppendageChainState& state,
        int32 linkIndex, const FVector& start, const FVector& end, const FVector& probeEnd, const FVector& lead)
    {
        FKMAppendageContactState& motion = state.Links[linkIndex].MotionContact;
        FKMAppendageTraceLink* trace = GetTraceLink(state, linkIndex);
        if (state.PreviousWorldPositions.IsValidIndex(linkIndex + 1) == true)
        {
            const FVector previous = state.PreviousWorldPositions[linkIndex + 1];
            const FVector predicted = end + lead;
            const double travel = FVector::Distance(previous, predicted);
            if (travel > 0.05 && travel <= 4.0 * MaxCacheLeadWorld)
            {
                FHitResult hit;
                if (query.Sweep(previous, predicted, hit, trace, EKMAppendageTraceStage::CachedMotion) == true &&
                    hit.bStartPenetrating == false)
                {
                    FKMAppendageContactState candidate;
                    RecordContact(candidate, hit, previous);
                    if (candidate.bIsActive == true)
                    {
                        motion = candidate;
                        return;
                    }
                }
            }
        }
        if (lead.IsNearlyZero() == false)
        {
            // If a moving chain is about to intersect, sample the future
            // segment as well. The actual hit face is used, not an invented
            // expanded collision radius. Prefer a real crossing to overlap.
            FHitResult hit;
            const FVector predictedStart = start + lead;
            const FVector predictedEnd = probeEnd + lead;
            if (query.Sweep(predictedStart, predictedEnd, hit, trace,
                EKMAppendageTraceStage::CachedPrediction) == true && hit.bStartPenetrating == false)
            {
                RecordContact(motion, hit, predictedStart);
            }
        }
    }

    void SampleCachedSurface(const FAppendageSceneQuery& query, FKMAppendageChainState& state,
        const FTransform& meshWorld, const FVector& lead)
    {
        // A cache query can miss subsequent spans when their old corrected
        // positions are clear but the new free pose bends into the same wall.
        // Confirm distal continuation with an actual short normal sweep.
        // Never extend a plane blindly past a finite wall's edge.
        const FVector root = meshWorld.TransformPosition(state.Positions[0]);
        for (int32 linkIndex = 1; linkIndex < state.Links.Num(); ++linkIndex)
        {
            FKMAppendageLinkState& link = state.Links[linkIndex];
            if (link.VisibleContact.bIsActive == true || link.DesiredContact.bIsActive == true ||
                link.MotionContact.bIsActive == true || link.SupportContact.bIsActive == true)
            {
                continue;
            }
            const FVector desired = meshWorld.TransformPosition(state.DesiredPositions[linkIndex + 1]) + lead;
            const double length = meshWorld.TransformVector(state.DesiredPositions[linkIndex + 1] -
                state.DesiredPositions[linkIndex]).Size();
            const double patch = FMath::Max(length * PatchLengthMultiplier, 2.0);

            const FKMAppendageContactState* best = nullptr;
            double bestDistanceSquared = FMath::Square(patch);
            const int32 first = FMath::Max(0, linkIndex - SideNeighborLinks);
            for (int32 previousIndex = linkIndex - 1; previousIndex >= first; --previousIndex)
            {
                const FKMAppendageLinkState& previous = state.Links[previousIndex];
                const FKMAppendageContactState* contacts[] =
                {
                    &previous.VisibleContact, &previous.DesiredContact, &previous.MotionContact, &previous.SupportContact
                };
                for (const FKMAppendageContactState* contact : contacts)
                {
                    if (contact->bIsActive == false || contact->bIsInitialOverlap == true ||
                        contact->bIsDynamic == true || contact->ColliderId == 0 ||
                        FVector::DotProduct(root - contact->PointWorld, contact->NormalWorld) < -ContactSkinWorld)
                    {
                        continue;
                    }
                    const FVector offset = desired - contact->PointWorld;
                    if (FVector::DotProduct(offset, contact->NormalWorld) > length * 0.25)
                    {
                        continue;
                    }
                    const double distanceSquared = FVector::VectorPlaneProject(offset, contact->NormalWorld).SizeSquared();
                    if (distanceSquared <= bestDistanceSquared)
                    {
                        best = contact;
                        bestDistanceSquared = distanceSquared;
                    }
                }
            }
            if (best == nullptr)
            {
                continue;
            }

            const FVector normal = best->NormalWorld;
            const FVector center = desired - normal * FVector::DotProduct(desired - best->PointWorld, normal);
            const double distance = FMath::Max(2.0, static_cast<double>(query.Shape.GetSphereRadius()) + ContactSkinWorld);
            const FVector start = center + normal * distance;
            const FVector end = center - normal * distance;
            if (state.Trace.bIsSampling == true)
            {
                ++state.Trace.SurfaceProbes;
            }
            FHitResult hit;
            if (query.Sweep(start, end, hit, GetTraceLink(state, linkIndex),
                EKMAppendageTraceStage::CachedSurface) == true && hit.bStartPenetrating == false)
            {
                FKMAppendageContactState contact;
                RecordContact(contact, hit, start);
                if (contact.bIsActive == true && contact.ColliderId == best->ColliderId &&
                    FVector::DotProduct(contact.NormalWorld, normal) > 0.98)
                {
                    link.MotionContact = contact;
                    if (state.Trace.bIsSampling == true)
                    {
                        ++state.Trace.SurfaceHits;
                    }
                }
            }
        }
    }

    void SamplePersistentSupport(const FAppendageSceneQuery& query, FKMAppendageChainState& state,
        const FTransform& meshWorld, const FVector& rootCS, double gap)
    {
        if (state.bHasPose == false || state.SideLocks.IsEmpty() == true ||
            state.PreviousWorldPositions.Num() != state.Links.Num() + 1)
        {
            return;
        }
        const FVector previousRootCS = state.PreviousMeshWorld.InverseTransformPosition(state.PreviousWorldPositions[0]);
        const FVector rootShift = rootCS - previousRootCS;
        const FVector rootWorld = meshWorld.TransformPosition(rootCS);
        const double radius = static_cast<double>(query.Shape.GetSphereRadius());
        const double maxPenetration = FMath::Max(gap, 2.0 * radius);

        for (int32 linkIndex = 0; linkIndex < state.Links.Num(); ++linkIndex)
        {
            FKMAppendageLinkState& link = state.Links[linkIndex];
            const FVector previousStart = meshWorld.TransformPosition(
                state.PreviousMeshWorld.InverseTransformPosition(state.PreviousWorldPositions[linkIndex]) + rootShift);
            const FVector previousEnd = meshWorld.TransformPosition(
                state.PreviousMeshWorld.InverseTransformPosition(state.PreviousWorldPositions[linkIndex + 1]) + rootShift);
            const FVector candidates[] = { previousEnd, FMath::Lerp(previousStart, previousEnd, 0.5) };
            const FKMAppendageContactPlane* best = nullptr;
            FVector bestCenter = FVector::ZeroVector;
            double bestScore = 1.e30;
            for (const FKMAppendageContactPlane& lock : state.SideLocks)
            {
                if (lock.ColliderId == 0 || lock.bIsDynamic == true ||
                    FMath::Abs(lock.LinkIndex - linkIndex) > SideNeighborLinks ||
                    FVector::DotProduct(rootWorld - lock.PointWorld, lock.NormalWorld) < -ContactSkinWorld)
                {
                    continue;
                }
                for (const FVector& candidate : candidates)
                {
                    const FVector offset = candidate - lock.PointWorld;
                    const double signedDistance = FVector::DotProduct(offset, lock.NormalWorld);
                    const double tangentSquared = FVector::VectorPlaneProject(offset, lock.NormalWorld).SizeSquared();
                    if (signedDistance > gap || signedDistance < -maxPenetration ||
                        tangentSquared > FMath::Square(lock.PatchRadiusWorld))
                    {
                        continue;
                    }
                    const double score = FMath::Abs(signedDistance) +
                        0.02 * FMath::Sqrt(tangentSquared) + 0.1 * FMath::Abs(lock.LinkIndex - linkIndex);
                    if (score < bestScore)
                    {
                        best = &lock;
                        bestScore = score;
                        bestCenter = candidate - lock.NormalWorld * signedDistance;
                    }
                }
            }
            if (best == nullptr)
            {
                continue;
            }

            // Confirm the same surface even when the corrected span is already
            // outside collision. A missing face (edge, removal, movement) does
            // not receive a hard plane. No scene query on worker threads.
            const FVector normal = best->NormalWorld;
            const double probeDistance = FMath::Max(2.0, radius + gap + ContactSkinWorld);
            const FVector start = bestCenter + normal * probeDistance;
            const FVector end = bestCenter - normal * probeDistance;
            if (state.Trace.bIsSampling == true)
            {
                ++state.Trace.SupportProbes;
            }
            FHitResult hit;
            if (query.Sweep(start, end, hit, GetTraceLink(state, linkIndex),
                EKMAppendageTraceStage::PersistentSupport) == true && hit.bStartPenetrating == false)
            {
                FKMAppendageContactState contact;
                RecordContact(contact, hit, start);
                if (contact.bIsActive == true && contact.ColliderId == best->ColliderId &&
                    FVector::DotProduct(contact.NormalWorld, normal) > 0.98)
                {
                    contact.bIsSupport = true;
                    link.SupportContact = contact;
                    if (state.Trace.bIsSampling == true)
                    {
                        ++state.Trace.SupportHits;
                    }
                }
            }
        }
    }

    void UpdateSupportMotionDiagnostics(FKMAppendageChainState& state, const FTransform& meshWorld)
    {
        if (state.Trace.bIsSampling == true)
        {
            state.Trace.NormalReversals = 0;
            state.Trace.MaxNormalStep = 0.0;
            state.Trace.MaxRootNormalStep = 0.0;
            state.Trace.MaxInputNormalStep = 0.0;
            state.Trace.MaxFreeNormalStep = 0.0;
            state.Trace.MaxSolverNormalStep = 0.0;
        }
        const FVector rootDelta = state.bHasPose == true && state.PreviousWorldPositions.IsValidIndex(0) == true ?
            meshWorld.TransformPosition(state.Positions[0]) - state.PreviousWorldPositions[0] : FVector::ZeroVector;
        for (int32 index = 0; index < state.Links.Num(); ++index)
        {
            FKMAppendageLinkState& link = state.Links[index];
            const FKMAppendageContactState& support = link.SupportContact;
            const bool bSupported = state.bHasPose == true && support.bIsActive == true &&
                state.PreviousWorldPositions.IsValidIndex(index + 1) == true;
            // A distal link may flap even if only its proximal neighbor is
            // supported. Use the nearest confirmed contact normal for diagnosis
            // (never for additional collision constraints).
            FVector normal = bSupported == true ? support.NormalWorld : FVector::ZeroVector;
            int32 sourceLink = bSupported == true ? index : INDEX_NONE;
            int32 nearest = state.Links.Num() + 1;
            if (normal.IsNearlyZero() == true)
            {
                for (const FKMAppendageContactPlane& plane : state.ContactPlanes)
                {
                    const int32 distance = FMath::Abs(index - plane.LinkIndex);
                    if (plane.bIsHard == true && plane.bIsDynamic == false && distance < nearest)
                    {
                        nearest = distance;
                        normal = plane.NormalWorld;
                        sourceLink = plane.LinkIndex;
                    }
                }
            }
            double step = 0.0;
            bool bReversed = false;
            if (state.bHasPose == true && normal.IsNearlyZero() == false &&
                state.PreviousWorldPositions.IsValidIndex(index + 1) == true)
            {
                step = FVector::DotProduct(meshWorld.TransformPosition(state.Positions[index + 1]) -
                    state.PreviousWorldPositions[index + 1], normal);
                bReversed = FVector::DotProduct(link.PreviousSupportNormal, normal) > 0.95 &&
                    FMath::Abs(step) >= SupportNormalReversalCm &&
                    FMath::Abs(link.PreviousNormalStep) >= SupportNormalReversalCm &&
                    step * link.PreviousNormalStep < 0.0;
                link.PreviousSupportNormal = normal;
            }
            else
            {
                link.PreviousSupportNormal = FVector::ZeroVector;
            }
            link.PreviousNormalStep = step;
            if (state.Trace.bIsSampling == true && state.Trace.Links.IsValidIndex(index) == true)
            {
                FKMAppendageTraceLink& trace = state.Trace.Links[index];
                trace.bIsSupported = bSupported;
                trace.NormalStep = step;
                trace.bIsNormalReversal = bReversed;
                trace.NormalSourceLink = sourceLink;
                trace.RootNormalStep = FVector::DotProduct(rootDelta, normal);
                trace.RelativeNormalStep = step - trace.RootNormalStep;
                trace.bIsMotionHistoryValid = state.bHasPose == true && normal.IsNearlyZero() == false &&
                    state.PreviousWorldPositions.IsValidIndex(index + 1) == true &&
                    state.Input.IsValidIndex(index + 1) == true &&
                    state.PreviousInputWorldPositions.IsValidIndex(index + 1) == true &&
                    state.PreviousFreeWorldPositions.IsValidIndex(index + 1) == true;
                trace.InputNormalStep = 0.0;
                trace.FreeNormalStep = 0.0;
                trace.SolverNormalStep = 0.0;
                if (trace.bIsMotionHistoryValid == true)
                {
                    trace.InputNormalStep = FVector::DotProduct(meshWorld.TransformPosition(
                        state.Input[index + 1].GetLocation()) - state.PreviousInputWorldPositions[index + 1], normal);
                    trace.FreeNormalStep = FVector::DotProduct(meshWorld.TransformPosition(
                        state.DesiredPositions[index + 1]) - state.PreviousFreeWorldPositions[index + 1], normal);
                    // Change of the correction offset, not a physics force.
                    trace.SolverNormalStep = step - trace.FreeNormalStep;
                }
                state.Trace.MaxRootNormalStep = FMath::Max(state.Trace.MaxRootNormalStep, FMath::Abs(trace.RootNormalStep));
                state.Trace.MaxInputNormalStep = FMath::Max(state.Trace.MaxInputNormalStep, FMath::Abs(trace.InputNormalStep));
                state.Trace.MaxFreeNormalStep = FMath::Max(state.Trace.MaxFreeNormalStep, FMath::Abs(trace.FreeNormalStep));
                state.Trace.MaxSolverNormalStep = FMath::Max(state.Trace.MaxSolverNormalStep, FMath::Abs(trace.SolverNormalStep));
                state.Trace.NormalReversals += bReversed == true ? 1 : 0;
                state.Trace.MaxNormalStep = FMath::Max(state.Trace.MaxNormalStep, FMath::Abs(step));
            }
        }
        state.PreviousRootWorldStep = rootDelta;
    }

    const TCHAR* TraceStageName(EKMAppendageTraceStage stage)
    {
        switch (stage)
        {
        case EKMAppendageTraceStage::CachedVisible:   return TEXT("CV");
        case EKMAppendageTraceStage::CachedDesired:   return TEXT("CD");
        case EKMAppendageTraceStage::CachedMotion:    return TEXT("CM");
        case EKMAppendageTraceStage::CachedPrediction:return TEXT("CP");
        case EKMAppendageTraceStage::CachedSurface:   return TEXT("CS");
        case EKMAppendageTraceStage::PersistentSupport:return TEXT("SU");
        case EKMAppendageTraceStage::SeedDesired:     return TEXT("SD");
        case EKMAppendageTraceStage::SeedResolve:     return TEXT("SR");
        case EKMAppendageTraceStage::SeedMotion:      return TEXT("SM");
        case EKMAppendageTraceStage::SolverRecheck:   return TEXT("PR");
        case EKMAppendageTraceStage::FinalResolve:    return TEXT("FR");
        case EKMAppendageTraceStage::FinalMotion:     return TEXT("FM");
        case EKMAppendageTraceStage::CurvatureRecheck: return TEXT("CR");
        case EKMAppendageTraceStage::Readback:        return TEXT("RB");
        case EKMAppendageTraceStage::ReadbackComplex: return TEXT("RC");
        case EKMAppendageTraceStage::RelaxGround:     return TEXT("RG");
        default:                                     return TEXT("NA");
        }
    }

    FString TraceVector(const FVector& v)
    {
        return FString::Printf(TEXT("%.4f,%.4f,%.4f"), v.X, v.Y, v.Z);
    }

    double DirectionAngleDegrees(const FVector& first, const FVector& second)
    {
        if (first.IsNearlyZero() == true || second.IsNearlyZero() == true)
        {
            return -1.0;
        }
        const double cosine = FMath::Clamp(FVector::DotProduct(first.GetSafeNormal(),
            second.GetSafeNormal()), -1.0, 1.0);
        return FMath::RadiansToDegrees(FMath::Acos(cosine));
    }

    double JointAngleDegrees(const TArray<FVector>& positions, int32 index)
    {
        if (index <= 0 || index + 1 >= positions.Num())
        {
            return -1.0;
        }
        return DirectionAngleDegrees(positions[index] - positions[index - 1],
            positions[index + 1] - positions[index]);
    }

    double MaxJointAngleDegrees(const TArray<FVector>& positions)
    {
        double result = -1.0;
        for (int32 index = 1; index + 1 < positions.Num(); ++index)
        {
            result = FMath::Max(result, JointAngleDegrees(positions, index));
        }
        return result;
    }

    double TotalJointBendDegrees(const TArray<FVector>& positions)
    {
        double total = 0.0;
        for (int32 joint = 1; joint + 1 < positions.Num(); ++joint)
        {
            total += FMath::Max(0.0, DirectionAngleDegrees(positions[joint] - positions[joint - 1],
                positions[joint + 1] - positions[joint]));
        }
        return total;
    }

    void StartTraceSample(FKMAppendageChainState& state, uint64 sample, uint64 frame, uint32 boneRevision,
        bool bEventDriven = false, bool bPeriodic = true)
    {
        state.Trace.bIsSampling = state.Bones.Num() >= 2;
        state.Trace.bIsPending = false;
        if (state.Trace.bIsSampling == false)
        {
            return;
        }
        state.Trace.bIsEventDriven = bEventDriven;
        state.Trace.bIsPeriodic = bPeriodic;
        state.Trace.Sample = sample;
        state.Trace.Frame = frame;
        state.Trace.BoneRevisionBefore = boneRevision;
        state.Trace.SolverPasses = 0;
        state.Trace.HardPlanes = 0;
        state.Trace.MergedPlanes = 0;
        state.Trace.SuppressedPlanes = 0;
        state.Trace.InfeasibleLinks = 0;
        state.Trace.SideCorrectedPlanes = 0;
        state.Trace.SideLockCount = 0;
        state.Trace.LookAheadCaps = 0;
        state.Trace.CurvatureAttempts = 0;
        state.Trace.CurvatureAccepted = 0;
        state.Trace.CurvatureRejected = 0;
        state.Trace.CurvatureSceneRejected = 0;
        state.Trace.CurvatureBeforeDegrees = 0.0;
        state.Trace.CurvatureAfterDegrees = 0.0;
        state.Trace.SurfaceProbes = 0;
        state.Trace.SurfaceHits = 0;
        state.Trace.SupportProbes = 0;
        state.Trace.SupportHits = 0;
        state.Trace.SupportedLinks = 0;
        state.Trace.DampedLinks = 0;
        state.Trace.TransitionDampedLinks = 0;
        state.Trace.MaxTransitionReduction = 0.0;
        state.Trace.MaxRootNormalStep = 0.0;
        state.Trace.MaxInputNormalStep = 0.0;
        state.Trace.MaxFreeNormalStep = 0.0;
        state.Trace.MaxSolverNormalStep = 0.0;
        state.Trace.NormalReversals = 0;
        state.Trace.MaxNormalStep = 0.0;
        state.Trace.PlaneViolationLinks = 0;
        state.Trace.MaxPlaneViolation = 0.0;
        state.Trace.CacheLeadDistance = 0.0;
        state.Trace.EvaluationCount = 0;
        state.Trace.Links.Reset();
        state.Trace.Links.SetNum(state.Links.Num());
        state.Trace.PreviousPositions.Reset();
        state.Trace.SeedPositions.Reset();
        state.Trace.RelaxedPositions.Reset();
        state.Trace.SolverPositions.Reset();
        state.Trace.OutputRotations.Init(FQuat::Identity, state.Bones.Num());
    }

    // Flush completed samples on the game thread only. The readback is the
    // mesh's finalized CPU pose, not necessarily the original evaluation pose
    // (e.g. later nodes, interpolation or component changes can modify it).
    void FlushTraceSample(FKMAppendageChainState& state, int32 chainIndex,
        const USkeletalMeshComponent& mesh, uint64 flushFrame)
    {
        FKMAppendageChainTrace& trace = state.Trace;
        if (trace.bIsPending == false)
        {
            return;
        }
        check(IsInGameThread());
        trace.bIsPending = false;

        TArray<FVector> input;
        input.Reserve(state.Input.Num());
        for (const FTransform& transform : state.Input)
        {
            input.Add(transform.GetLocation());
        }

        const TArray<FTransform>& meshTransforms = mesh.GetComponentSpaceTransforms();
        TArray<FVector> readback;
        TArray<double> rotationErrors;
        bool bReadbackValid = state.MeshBoneIndices.Num() == state.Bones.Num();
        double maxPositionError = 0.0;
        double maxRotationError = 0.0;

        if (bReadbackValid == true)
        {
            readback.Reserve(state.MeshBoneIndices.Num());
            rotationErrors.Reserve(state.MeshBoneIndices.Num());
            for (int32 index = 0; index < state.MeshBoneIndices.Num(); ++index)
            {
                const int32 meshIndex = state.MeshBoneIndices[index];
                if (meshTransforms.IsValidIndex(meshIndex) == false)
                {
                    bReadbackValid = false;
                    break;
                }
                const FTransform& actual = meshTransforms[meshIndex];
                readback.Add(actual.GetLocation());
                const double positionError = FVector::Distance(actual.GetLocation(), state.Positions[index]);
                const double rotationError = FMath::RadiansToDegrees(
                    trace.OutputRotations[index].AngularDistance(actual.GetRotation()));
                rotationErrors.Add(rotationError);
                maxPositionError = FMath::Max(maxPositionError, positionError);
                maxRotationError = FMath::Max(maxRotationError, rotationError);
            }
        }
        if (bReadbackValid == false)
        {
            readback.Reset();
            rotationErrors.Reset();
            maxPositionError = -1.0;
            maxRotationError = -1.0;
        }

        // Extra diagnostic sweeps do not feed the solver. Test the finalized
        // pose at the sampled mesh transform. The world is queried at flush
        // time, so moving obstacles can differ from the evaluated sample.
        if (bReadbackValid == true && mesh.GetWorld() != nullptr)
        {
            const FAppendageSceneQuery query(mesh, static_cast<float>(trace.Radius), trace.bIsTraceComplex, false, trace.bIsWorldDynamicCollisionEnabled);
            const FAppendageSceneQuery complexQuery(mesh, static_cast<float>(trace.Radius), true, false, trace.bIsWorldDynamicCollisionEnabled);
            for (int32 linkIndex = 0; linkIndex < trace.Links.Num(); ++linkIndex)
            {
                const FVector start = trace.MeshWorld.TransformPosition(readback[linkIndex]);
                const FVector end = trace.MeshWorld.TransformPosition(readback[linkIndex + 1]);
                FHitResult normalHit;
                const bool bHit = query.Sweep(start, end, normalHit,
                    &trace.Links[linkIndex], EKMAppendageTraceStage::Readback);
                // Compare complex geometry when the configured query misses.
                if (trace.bIsTraceComplex == false && bHit == false)
                {
                    FHitResult complexHit;
                    complexQuery.Sweep(start, end, complexHit,
                        &trace.Links[linkIndex], EKMAppendageTraceStage::ReadbackComplex);
                }
            }
        }

        const unsigned long long sample = static_cast<unsigned long long>(trace.Sample);
        const unsigned long long frame = static_cast<unsigned long long>(trace.Frame);
        const unsigned long long flush = static_cast<unsigned long long>(flushFrame);
        int32 readbackHits = 0;
        int32 complexOnlyHits = 0;
        for (const FKMAppendageTraceLink& link : trace.Links)
        {
            readbackHits += link.Sweeps[static_cast<int32>(EKMAppendageTraceStage::Readback)].Hits;
            complexOnlyHits += link.Sweeps[static_cast<int32>(EKMAppendageTraceStage::ReadbackComplex)].Hits;
        }
        // Capture every evaluated frame (debug only) and select after readback.
        // Mask bits: 1 contact enter, 2 release, 4 bend, 8 direction,
        // 16 readback hit, 32 solver violation, 64 normal reversal,
        // 128 support transition, 256 bend delta, 512 output mismatch,
        // 1024 curvature repair, 2048 transition normal damping.
        uint32 events = 0;
        const bool bContact = trace.HardPlanes > 0;
        const bool bSupport = trace.SupportedLinks > 0;
        if (bContact == true && state.bIsPreviousTraceContact == false) { events |= 1u; }
        if (bContact == false && state.bIsPreviousTraceContact == true) { events |= 2u; }
        if (bSupport != state.bIsPreviousTraceSupport) { events |= 128u; }
        state.bIsPreviousTraceContact = bContact;
        state.bIsPreviousTraceSupport = bSupport;

        double maxDirectionDelta = 0.0;
        double maxJointDelta = 0.0;
        double maxOverflow = 0.0;
        for (const FKMAppendageTraceLink& link : trace.Links)
        {
            maxDirectionDelta = FMath::Max(maxDirectionDelta, link.PreviousDirectionDeltaDegrees);
        }
        for (int32 index = 1; index < state.Positions.Num() - 1; ++index)
        {
            const double angle = JointAngleDegrees(state.Positions, index);
            const double previous = JointAngleDegrees(trace.PreviousPositions, index);
            if (angle >= 0.0 && previous >= 0.0)
            {
                maxJointDelta = FMath::Max(maxJointDelta, FMath::Abs(angle - previous));
            }
            if (trace.bIsPassThrough == false && state.BendCosines.IsValidIndex(index - 1) == true)
            {
                const double limit = FMath::RadiansToDegrees(FMath::Acos(
                    FMath::Clamp(state.BendCosines[index - 1], -1.0, 1.0)));
                maxOverflow = FMath::Max(maxOverflow, angle - limit);
            }
        }
        if (MaxJointAngleDegrees(state.Positions) >= EventBendDegrees ||
            maxOverflow >= EventBendOverflowDegrees) { events |= 4u; }
        if (maxDirectionDelta >= EventDirectionDegrees) { events |= 8u; }
        if (readbackHits > 0 || complexOnlyHits > 0) { events |= 16u; }
        if (trace.InfeasibleLinks > 0 || trace.PlaneViolationLinks > 0 ||
            state.UnresolvedLinks > 0) { events |= 32u; }
        if (trace.NormalReversals > 0) { events |= 64u; }
        if (trace.CurvatureAttempts > 0) { events |= 1024u; }
        if (trace.TransitionDampedLinks > 0) { events |= 2048u; }
        if (maxJointDelta >= EventJointDeltaDegrees) { events |= 256u; }
        if (bReadbackValid == false || maxPositionError > 0.1 || maxRotationError > 0.5) { events |= 512u; }

        const bool bEventChanged = state.LastTraceEvents != events;
        state.LastTraceEvents = events;
        if (trace.bIsEventDriven == true && events == 0 && trace.bIsPeriodic == false)
        {
            return;
        }
        const bool bFullDetails = trace.bIsEventDriven == false ||
            (events != 0 && bEventChanged == true) ||
            (trace.bIsPeriodic == true && (bContact == true || bSupport == true || events != 0));
        const bool bDumpDetails = bFullDetails == true || events != 0;

        const FTransform flushWorld = mesh.GetComponentTransform();
        UE_LOG(LogKMAppendage, Log,
            TEXT("KMAP125|C|s=%llu|f=%llu|flush=%llu|rev=%u|revRB=%u|mesh=%s|c=%d|path=%s|events=%u|periodic=%d|detail=%d|n=%d|mode=%d|dt=%.5f|alpha=%.4f|actualAlpha=%.4f|control=%.4f|radius=%.3f|complex=%d|dynamic=%d|hard=%d|merged=%d|suppressed=%d|infeasible=%d|sideFix=%d|locks=%d|lookAhead=%d|curveTry=%d|curveOK=%d|curveDrop=%d|curveSceneDrop=%d|curveBefore=%.2f|curveAfter=%.2f|planeFail=%d|planeDepth=%.4f|lead=%.4f|surface=%d/%d|support=%d/%d|supported=%d|damped=%d|transDamped=%d|transReduce=%.4f|maxRootStep=%.4f|maxInputStep=%.4f|maxFreeStep=%.4f|maxSolverStep=%.4f|wide=%d|shapeWeight=%.3f|rootSpeed=%.2f|travelRate=%.3f|waveHz=%.3f|freeSag=%.2f|finalSag=%.2f|lateralRatio=%.3f|tipRelSpeed=%.2f|bendSumFree=%.2f|bendSumFinal=%.2f|rootMid=%.2f|midTip=%.2f|motionState=%d|rangeScale=%.3f|speedScale=%.3f|phase=%.3f|sweepPhase=%.3f|maxRoll=%.2f|probePhase=%d|probeProgress=%.3f|probeContact=%d|probeTarget=%s|probeFreeError=%.2f|probeFinalError=%.2f|groundFound=%d|groundGuided=%d|groundGap=%.2f|relaxRootPitch=%.2f|relaxTipPitch=%.2f|relaxTipHeight=%.3f|relaxUpWorld=%s|relaxForwardWorld=%s|relaxFrameSource=%d|requestTipYaw=%.2f|freeTipYaw=%.2f|finalTipYaw=%.2f|rootLag=%.2f|tipLag=%.2f|headF=%s|headOut=%s|headUp=%s|reversal=%d|maxNormalStep=%.4f|maxDirDelta=%.2f|maxJointDelta=%.2f|maxOver=%.2f|pass=%d|eval=%d|solver=%d|planes=%d|unresolved=%d|overlap=%d|rbValid=%d|rbHit=%d|rcHit=%d|maxIn=%.2f|maxFree=%.2f|maxSeed=%.2f|maxRelax=%.2f|maxSolve=%.2f|maxFinal=%.2f|maxRB=%.2f|maxPosErr=%.4f|maxRotErr=%.3f|meshPos=%s|meshRot=%s|meshScale=%s|flushMove=%.4f|flushTurn=%.3f"),
            sample, frame, flush, trace.BoneRevisionBefore, mesh.GetBoneTransformRevisionNumber(),
            *mesh.GetPathName(), chainIndex,
            trace.bIsDirect == true ? TEXT("GT") : TEXT("Cache"), events, trace.bIsPeriodic == true ? 1 : 0, bFullDetails == true ? 1 : 0,
            state.Links.Num(), trace.Mode, trace.DeltaSeconds, trace.Alpha, trace.ActualAlpha,
            state.ControlWeight, trace.Radius, trace.bIsTraceComplex == true ? 1 : 0,
            trace.bIsWorldDynamicCollisionEnabled == true ? 1 : 0, trace.HardPlanes,
            trace.MergedPlanes, trace.SuppressedPlanes, trace.InfeasibleLinks,
            trace.SideCorrectedPlanes, trace.SideLockCount, trace.LookAheadCaps,
            trace.CurvatureAttempts, trace.CurvatureAccepted, trace.CurvatureRejected, trace.CurvatureSceneRejected,
            trace.CurvatureBeforeDegrees, trace.CurvatureAfterDegrees, trace.PlaneViolationLinks,
            trace.MaxPlaneViolation, trace.CacheLeadDistance, trace.SurfaceHits, trace.SurfaceProbes,
            trace.SupportHits, trace.SupportProbes, trace.SupportedLinks, trace.DampedLinks,
            trace.TransitionDampedLinks, trace.MaxTransitionReduction, trace.MaxRootNormalStep,
            trace.MaxInputNormalStep, trace.MaxFreeNormalStep, trace.MaxSolverNormalStep,
            trace.bIsWideExploration == true ? 1 : 0, trace.ShapeWeight,
            trace.RootWorldSpeed, trace.TravelRate, trace.MotionClockRate, trace.FreeSagittalAngle,
            trace.FinalSagittalAngle, trace.FreeLateralRatio, trace.TipRelativeSpeed,
            trace.FreeTotalBend, trace.FinalTotalBend, trace.FreeRootMidAngle, trace.FreeMidTipAngle, trace.MotionState,
            trace.MotionRangeScale, trace.MotionSpeedScale, trace.WavePhase,
            trace.SweepPhase, trace.MaxAppliedRollDegrees,
            trace.RelaxProbePhase, trace.RelaxProbeProgress, trace.bIsRelaxTipContact == true ? 1 : 0,
            *TraceVector(trace.RelaxProbeTarget), trace.RelaxProbeFreeError, trace.RelaxProbeFinalError,
            trace.bIsRelaxGroundFound == true ? 1 : 0, trace.bIsRelaxGroundGuided == true ? 1 : 0, trace.RelaxGroundGap,
            trace.RelaxRootPitch, trace.RelaxTipPitch, trace.RelaxTipHeight, *TraceVector(trace.RelaxUpWorld),
            *TraceVector(trace.RelaxForwardWorld), trace.RelaxFrameSource,
            trace.RequestedTipYaw, trace.FreeTipYaw, trace.FinalTipYaw, trace.RootFollowLag, trace.TipFollowLag,
            *TraceVector(trace.ExplorationForward), *TraceVector(trace.ExplorationOutward), *TraceVector(trace.ExplorationUp),
            trace.NormalReversals, trace.MaxNormalStep, maxDirectionDelta, maxJointDelta, maxOverflow,
            trace.bIsPassThrough == true ? 1 : 0, trace.EvaluationCount, trace.SolverPasses,
            state.ContactPlanes.Num(), state.UnresolvedLinks, state.InitialOverlapLinks,
            bReadbackValid == true ? 1 : 0, readbackHits, complexOnlyHits,
            MaxJointAngleDegrees(input), MaxJointAngleDegrees(state.DesiredPositions),
            MaxJointAngleDegrees(trace.SeedPositions), MaxJointAngleDegrees(trace.RelaxedPositions),
            MaxJointAngleDegrees(trace.SolverPositions), MaxJointAngleDegrees(state.Positions),
            MaxJointAngleDegrees(readback), maxPositionError, maxRotationError,
            *TraceVector(trace.MeshWorld.GetLocation()), *trace.MeshWorld.GetRotation().ToString(),
            *TraceVector(trace.MeshWorld.GetScale3D()),
            FVector::Distance(trace.MeshWorld.GetLocation(), flushWorld.GetLocation()),
            FMath::RadiansToDegrees(trace.MeshWorld.GetRotation().AngularDistance(flushWorld.GetRotation())));

        if (bDumpDetails == false)
        {
            return;
        }

        if (bFullDetails == true)
        {
            for (const FKMAppendageContactPlane& plane : state.ContactPlanes)
            {
                UE_LOG(LogKMAppendage, Log,
                    TEXT("KMAP125|S|s=%llu|f=%llu|c=%d|link=%d|colliderId=%u|hard=%d|sideFix=%d|initial=%d|support=%d|w=%.4f|point=%s|normal=%s"),
                    sample, frame, chainIndex, plane.LinkIndex, plane.ColliderId,
                    plane.bIsHard == true ? 1 : 0, plane.bIsSideCorrected == true ? 1 : 0,
                    plane.bIsInitialOverlap == true ? 1 : 0, plane.bIsSupport == true ? 1 : 0, plane.Strength,
                    *TraceVector(plane.PointWorld), *TraceVector(plane.NormalWorld));
            }
        }

        // One row per joint (the root and tip have no two-link bend angle).
        for (int32 index = 0; index < state.Positions.Num(); ++index)
        {
            const int32 meshIndex = state.MeshBoneIndices.IsValidIndex(index) == true ?
                state.MeshBoneIndices[index] : INDEX_NONE;
            const FString boneName = meshIndex != INDEX_NONE && meshTransforms.IsValidIndex(meshIndex) == true ?
                mesh.GetBoneName(meshIndex).ToString() : FString(TEXT("NA"));
            const double finalAngle = JointAngleDegrees(state.Positions, index);
            const double prevAngle = JointAngleDegrees(trace.PreviousPositions, index);
            const double neighborAngle = JointAngleDegrees(state.Positions, index - 1);
            const double curveJump = finalAngle >= 0.0 && neighborAngle >= 0.0 ?
                FMath::Abs(finalAngle - neighborAngle) : -1.0;
            const double limit = trace.bIsPassThrough == false && index > 0 && state.BendCosines.IsValidIndex(index - 1) == true ?
                FMath::RadiansToDegrees(FMath::Acos(FMath::Clamp(state.BendCosines[index - 1], -1.0, 1.0))) : -1.0;
            const double over = finalAngle >= 0.0 && limit >= 0.0 ? FMath::Max(0.0, finalAngle - limit) : -1.0;
            const double length = state.Lengths.IsValidIndex(index) == true ? state.Lengths[index] : -1.0;
            const double lengthError = length >= 0.0 ?
                FVector::Distance(state.Positions[index], state.Positions[index + 1]) - length : -1.0;
            const double actualLengthError = length >= 0.0 && bReadbackValid == true ?
                FVector::Distance(readback[index], readback[index + 1]) - length : -1.0;
            const double previousDirectionDelta = trace.Links.IsValidIndex(index) == true ?
                trace.Links[index].PreviousDirectionDeltaDegrees : -1.0;
            const FKMAppendageLinkState* linkState = state.Links.IsValidIndex(index) == true ? &state.Links[index] : nullptr;

            const FKMAppendageTraceLink* linkTrace = trace.Links.IsValidIndex(index) == true ?
                &trace.Links[index] : nullptr;
            if (bFullDetails == false)
            {
                const bool bHit = linkTrace != nullptr &&
                    (linkTrace->Sweeps[static_cast<int32>(EKMAppendageTraceStage::Readback)].Hits > 0 ||
                        linkTrace->Sweeps[static_cast<int32>(EKMAppendageTraceStage::ReadbackComplex)].Hits > 0);
                const bool bReversed = linkTrace != nullptr && linkTrace->bIsNormalReversal == true;
                const bool bTransitionDamped = linkTrace != nullptr && linkTrace->bIsTransitionDamped == true;
                const bool bCurveJump = trace.CurvatureAttempts > 0 && curveJump >= 6.0;
                const bool bJointDelta = prevAngle >= 0.0 && finalAngle >= 0.0 &&
                    FMath::Abs(finalAngle - prevAngle) >= EventJointDeltaDegrees;
                if (finalAngle < EventBendDegrees && over < EventBendOverflowDegrees &&
                    previousDirectionDelta < EventDirectionDegrees && bHit == false &&
                    bReversed == false && bJointDelta == false && bCurveJump == false && bTransitionDamped == false)
                {
                    continue;
                }
            }

            FString queryCounts;
            if (trace.Links.IsValidIndex(index) == true)
            {
                for (int32 stageIndex = 0; stageIndex < static_cast<int32>(EKMAppendageTraceStage::Count); ++stageIndex)
                {
                    const FKMAppendageTraceSweep& sweep = trace.Links[index].Sweeps[stageIndex];
                    if (sweep.Tests > 0)
                    {
                        queryCounts += FString::Printf(TEXT("%s:%d/%d/%d/%d,"),
                            TraceStageName(static_cast<EKMAppendageTraceStage>(stageIndex)),
                            sweep.Tests, sweep.Hits, sweep.InitialOverlaps, sweep.bIsLastHit == true ? 1 : 0);
                    }
                }
            }

            UE_LOG(LogKMAppendage, Log,
                TEXT("KMAP125|B|s=%llu|f=%llu|c=%d|j=%d|bone=%s|in=%.2f|free=%.2f|seed=%.2f|relax=%.2f|solve=%.2f|fin=%.2f|rb=%.2f|prev=%.2f|lim=%.2f|over=%.2f|curveJump=%.2f|dirDelta=%.2f|support=%d|normalStep=%.4f|reversal=%d|normalRef=%d|endJ=%d|hist=%d|rootStep=%.4f|inputStep=%.4f|freeStep=%.4f|solverStep=%.4f|relativeStep=%.4f|trans=%d|transRef=%d|transTargetBefore=%.4f|transTargetAfter=%.4f|L=%.4f|dL=%.5f|dLRB=%.5f|ci=%.3f|v/d/m/u=%.3f,%.3f,%.3f,%.3f|pIn=%s|pFree=%s|pFinal=%s|pRB=%s|dPos=%.4f|dRot=%.3f|q=%s"),
                sample, frame, chainIndex, index, *boneName,
                JointAngleDegrees(input, index), JointAngleDegrees(state.DesiredPositions, index),
                JointAngleDegrees(trace.SeedPositions, index), JointAngleDegrees(trace.RelaxedPositions, index),
                JointAngleDegrees(trace.SolverPositions, index), finalAngle, JointAngleDegrees(readback, index),
                prevAngle, limit, over,
                curveJump,
                previousDirectionDelta,
                trace.Links.IsValidIndex(index) == true && trace.Links[index].bIsSupported == true ? 1 : 0,
                trace.Links.IsValidIndex(index) == true ? trace.Links[index].NormalStep : 0.0,
                trace.Links.IsValidIndex(index) == true && trace.Links[index].bIsNormalReversal == true ? 1 : 0,
                linkTrace != nullptr ? linkTrace->NormalSourceLink : INDEX_NONE,
                linkTrace != nullptr ? index + 1 : INDEX_NONE,
                linkTrace != nullptr && linkTrace->bIsMotionHistoryValid == true ? 1 : 0,
                linkTrace != nullptr ? linkTrace->RootNormalStep : 0.0,
                linkTrace != nullptr ? linkTrace->InputNormalStep : 0.0,
                linkTrace != nullptr ? linkTrace->FreeNormalStep : 0.0,
                linkTrace != nullptr ? linkTrace->SolverNormalStep : 0.0,
                linkTrace != nullptr ? linkTrace->RelativeNormalStep : 0.0,
                linkTrace != nullptr && linkTrace->bIsTransitionDamped == true ? 1 : 0,
                linkTrace != nullptr ? linkTrace->TransitionSourceLink : INDEX_NONE,
                linkTrace != nullptr ? linkTrace->TransitionStepBefore : 0.0,
                linkTrace != nullptr ? linkTrace->TransitionStepAfter : 0.0,
                length, lengthError, actualLengthError,
                state.ContactInfluences[index],
                linkState != nullptr ? linkState->VisibleContact.Weight : -1.0,
                linkState != nullptr ? linkState->DesiredContact.Weight : -1.0,
                linkState != nullptr ? linkState->MotionContact.Weight : -1.0,
                linkState != nullptr ? linkState->SupportContact.Weight : -1.0,
                *TraceVector(input[index]), *TraceVector(state.DesiredPositions[index]), *TraceVector(state.Positions[index]),
                bReadbackValid == true ? *TraceVector(readback[index]) : TEXT("NA"),
                bReadbackValid == true ? FVector::Distance(readback[index], state.Positions[index]) : -1.0,
                bReadbackValid == true ? rotationErrors[index] : -1.0, *queryCounts);

            if (trace.Links.IsValidIndex(index) == false)
            {
                continue;
            }

            if (linkState != nullptr && bFullDetails == true)
            {
                const FKMAppendageContactState* contacts[] =
                {
                    &linkState->VisibleContact, &linkState->DesiredContact, &linkState->MotionContact, &linkState->SupportContact
                };
                const TCHAR* types[] = { TEXT("V"), TEXT("D"), TEXT("M"), TEXT("U") };
                for (int32 contactIndex = 0; contactIndex < 4; ++contactIndex)
                {
                    const FKMAppendageContactState& contact = *contacts[contactIndex];
                    if (contact.Weight <= 0.0)
                    {
                        continue;
                    }
                    UE_LOG(LogKMAppendage, Log,
                        TEXT("KMAP125|P|s=%llu|f=%llu|c=%d|link=%d|kind=%s|w=%.4f|miss=%.4f|active=%d|dynamic=%d|colliderId=%u|initial=%d|support=%d|point=%s|normal=%s"),
                        sample, frame, chainIndex, index, types[contactIndex], contact.Weight,
                        contact.MissSeconds, contact.bIsActive == true ? 1 : 0, contact.bIsDynamic == true ? 1 : 0, contact.ColliderId, contact.bIsInitialOverlap == true ? 1 : 0, contact.bIsSupport == true ? 1 : 0,
                        *TraceVector(contact.PointWorld), *TraceVector(contact.NormalWorld));
                }
            }

            // Last hit per query stage, plus the final actual swept span. A
            // clear last result after intermediate hits is intentionally recorded.
            for (int32 stageIndex = 0; stageIndex < static_cast<int32>(EKMAppendageTraceStage::Count); ++stageIndex)
            {
                const FKMAppendageTraceSweep& sweep = trace.Links[index].Sweeps[stageIndex];
                if (sweep.Hits <= 0 ||
                    (bFullDetails == false &&
                        stageIndex != static_cast<int32>(EKMAppendageTraceStage::Readback) &&
                        stageIndex != static_cast<int32>(EKMAppendageTraceStage::ReadbackComplex)))
                {
                    continue;
                }
                UE_LOG(LogKMAppendage, Log,
                    TEXT("KMAP125|H|s=%llu|f=%llu|c=%d|link=%d|stage=%s|n=%d|hit=%d|ov=%d|lastHit=%d|hitOv=%d|time=%.5f|depth=%.4f|obj=%d|col=%s|start=%s|end=%s|location=%s|impact=%s|normal=%s|impactNormal=%s|lastStart=%s|lastEnd=%s"),
                    sample, frame, chainIndex, index,
                    TraceStageName(static_cast<EKMAppendageTraceStage>(stageIndex)),
                    sweep.Tests, sweep.Hits, sweep.InitialOverlaps,
                    sweep.bIsLastHit == true ? 1 : 0, sweep.bIsHitInitialOverlap == true ? 1 : 0,
                    sweep.HitTime, sweep.PenetrationDepth, sweep.ObjectType, *sweep.Collider,
                    *TraceVector(sweep.HitStartWorld), *TraceVector(sweep.HitEndWorld),
                    *TraceVector(sweep.HitLocationWorld), *TraceVector(sweep.ImpactPointWorld),
                    *TraceVector(sweep.NormalWorld), *TraceVector(sweep.ImpactNormalWorld),
                    *TraceVector(sweep.LastStartWorld), *TraceVector(sweep.LastEndWorld));
            }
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
    SharedExploration = FKMAppendageExplorationState{};
    LastTraceTime = -1.0;
    TraceSample = 0;
    QueryMesh.Reset();
    bHasRelaxMoverFrame = false;
    RelaxHeadForwardWorld = FVector::ZeroVector;
    RelaxSurfaceNormalWorld = FVector::UpVector;
    bIsUsingSameFrameCollision = false;
    for (FKMAppendageChainState& state : RuntimeChains)
    {
        state.bHasPose = false;
        state.Exploration = FKMAppendageExplorationState{};
        state.RelaxProbe = FKMAppendageRelaxProbeState{};
        state.RelaxGroundRequest = FKMAppendageRelaxGroundRequest{};
        state.RelaxGroundSample = FKMAppendageRelaxGroundSample{};
        state.ControlWeight = 0.0;
        state.Trace.bIsSampling = false;
        state.Trace.bIsPending = false;
        state.ContactPlanes.Reset();
        state.SideLocks.Reset();
        state.PreviousSurfacePoints.Reset();
        state.PreviousInputWorldPositions.Reset();
        state.PreviousFreeWorldPositions.Reset();
        state.PreviousRootWorldStep = FVector::ZeroVector;
        state.bIsPreviousTraceContact = false;
        state.bIsPreviousTraceSupport = false;
        state.LastTraceEvents = 0;
        state.PreviousMeshWorld = FTransform::Identity;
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
    SharedExploration = FKMAppendageExplorationState{};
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
        state.HeadParentBone = requiredBones.GetParentBoneIndex(start);
        for (const FCompactPoseBoneIndex index : state.Bones)
        {
            usedBones.Add(index.GetInt());
            const auto& meshIndices = requiredBones.GetBoneIndicesArray();
            state.MeshBoneIndices.Add(meshIndices.IsValidIndex(index.GetInt()) == true ?
                static_cast<int32>(meshIndices[index.GetInt()]) : INDEX_NONE);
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

    if (bIsAutoHeadFrameEnabled == true && RuntimeChains.Num() == 2 &&
        RuntimeChains[0].Bones.Num() >= 2 && RuntimeChains[1].Bones.Num() >= 2)
    {
        FKMAppendageChainState& first = RuntimeChains[0];
        FKMAppendageChainState& second = RuntimeChains[1];
        // A chain can start at feeler_001 instead of feeler_root. In that
        // case its immediate parent is not the shared head. Find a nearby
        // shared parent for frame calibration, without changing either chain.
        FCompactPoseBoneIndex firstParent = first.HeadParentBone;
        for (int32 firstDepth = 0; firstDepth <= 2 && firstParent.GetInt() != INDEX_NONE; ++firstDepth)
        {
            FCompactPoseBoneIndex secondParent = second.HeadParentBone;
            for (int32 secondDepth = 0; secondDepth <= 2 && secondParent.GetInt() != INDEX_NONE; ++secondDepth)
            {
                if (firstParent == secondParent)
                {
                    first.HeadParentBone = firstParent;
                    second.HeadParentBone = firstParent;
                    InitializeRelaxReferenceFrames(requiredBones);
                    return;
                }
                secondParent = requiredBones.GetParentBoneIndex(secondParent);
            }
            firstParent = requiredBones.GetParentBoneIndex(firstParent);
        }
    }
    InitializeRelaxReferenceFrames(requiredBones);
}

void FKMAnimNode_Appendage::InitializeRelaxReferenceFrames(const FBoneContainer& requiredBones)
{
    // Preview fallback: calibrate the anatomical forward in reference component
    // space, where SpineFollow also uses +Z as reference up. The incoming
    // animated antenna curve must never decide Relax's elevation sign.
    for (int32 chainIndex = 0; chainIndex < RuntimeChains.Num(); ++chainIndex)
    {
        FKMAppendageChainState& state = RuntimeChains[chainIndex];
        if (state.Bones.Num() < 2)
        {
            continue;
        }

        const FTransform root = GetReferenceComponentTransform(state.Bones[0], requiredBones);
        const FVector anchor = root.GetLocation();
        const FTransform head = state.HeadParentBone.GetInt() != INDEX_NONE ?
            GetReferenceComponentTransform(state.HeadParentBone, requiredBones) : root;
        const FVector tip = GetReferenceComponentTransform(state.Bones.Last(), requiredBones).GetLocation();
        const FVector chord = (tip - anchor).GetSafeNormal();
        FVector outward = anchor - head.GetLocation();
        FVector commonChord = chord;
        double bestDistance = 0.0;
        bool bHasPair = false;
        for (int32 otherIndex = 0; otherIndex < RuntimeChains.Num(); ++otherIndex)
        {
            const FKMAppendageChainState& other = RuntimeChains[otherIndex];
            if (otherIndex == chainIndex || other.Bones.Num() < 2)
            {
                continue;
            }

            const FVector otherAnchor = GetReferenceComponentTransform(other.Bones[0], requiredBones).GetLocation();
            const FVector separation = anchor - otherAnchor;
            if (separation.SizeSquared() > bestDistance)
            {
                bestDistance = separation.SizeSquared();
                outward = separation;
                const FVector otherTip = GetReferenceComponentTransform(other.Bones.Last(), requiredBones).GetLocation();
                commonChord = chord + (otherTip - otherAnchor).GetSafeNormal();
                bHasPair = true;
            }
        }

        const FVector up = FVector::UpVector;
        FVector referenceForward = FVector::VectorPlaneProject(commonChord, up).GetSafeNormal();
        const FVector side = FVector::VectorPlaneProject(outward, up).GetSafeNormal();
        if (bHasPair == true && side.IsNearlyZero() == false)
        {
            // The rest attachment separation determines the lateral axis.
            // Rest chords resolve front/back only, not pitch.
            const FVector candidate = FVector::CrossProduct(side, up).GetSafeNormal();
            const FVector signHint = SafeDirection(referenceForward, FVector::ForwardVector);
            referenceForward = FVector::DotProduct(candidate, signHint) < 0.0 ? -candidate : candidate;
        }
        referenceForward = SafeDirection(referenceForward, FVector::ForwardVector);
        const FAppendageExplorationFrame frame = MakeRelaxFrame(referenceForward, up, outward,
            FVector::ForwardVector, FVector::ZeroVector, chainIndex);
        state.RelaxReferenceForwardLocal = head.GetRotation().UnrotateVector(frame.Forward);
        state.RelaxReferenceOutwardLocal = head.GetRotation().UnrotateVector(frame.Outward);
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

    USkeletalMeshComponent* mesh = animInstance != nullptr ? animInstance->GetSkelMeshComponent() : nullptr;
    QueryMesh = mesh;
    bHasRelaxMoverFrame = false;
    RelaxHeadForwardWorld = FVector::ZeroVector;
    RelaxSurfaceNormalWorld = FVector::UpVector;
    for (int32 chainIndex = 0; chainIndex < RuntimeChains.Num(); ++chainIndex)
    {
        FKMAppendageChainState& state = RuntimeChains[chainIndex];
        if (mesh != nullptr)
        {
            FlushTraceSample(state, chainIndex, *mesh, GFrameCounter);
        }
        state.Trace.bIsPending = false;
        state.Trace.bIsSampling = false;
        state.RelaxGroundSample = FKMAppendageRelaxGroundSample{};
        ClearActiveContacts(state);
    }
    if (mesh == nullptr || mesh->GetWorld() == nullptr)
    {
        return;
    }

    // Read the same head path frame used by SpineFollow. Do this even when
    // same-frame collision skips cached queries below.
    const AActor* owner = mesh->GetOwner();
    const UKMSegmentMoverComponent* mover = owner != nullptr ?
        owner->FindComponentByClass<UKMSegmentMoverComponent>() : nullptr;
    if (Mode == EKMAppendageMode::Procedural && mover != nullptr && mover->HasHeadPath() == true)
    {
        const auto& history = mover->GetHeadPathHistory();
        RelaxHeadForwardWorld = mover->GetHeadWorldDirection().GetSafeNormal();
        if (history.IsEmpty() == false)
        {
            RelaxSurfaceNormalWorld = SafeDirection(history.Last().Normal, FVector::UpVector);
        }
        bHasRelaxMoverFrame = RelaxHeadForwardWorld.ContainsNaN() == false &&
            RelaxSurfaceNormalWorld.ContainsNaN() == false &&
            RelaxHeadForwardWorld.IsNearlyZero() == false;
    }

    if (bIsLoggingAppendageTrace == true && mesh->GetWorld()->IsGameWorld() == true)
    {
        const double now = FPlatformTime::Seconds();
        const double interval = FMath::Clamp(static_cast<double>(AppendageTraceInterval), 0.03, 2.0);
        const bool bPeriodic = LastTraceTime < 0.0 || now - LastTraceTime >= interval;
        if (bPeriodic == true)
        {
            LastTraceTime = now;
        }
        if (bIsEventTraceEnabled == true || bPeriodic == true)
        {
            ++TraceSample;
            for (FKMAppendageChainState& state : RuntimeChains)
            {
                StartTraceSample(state, TraceSample, GFrameCounter, mesh->GetBoneTransformRevisionNumber(),
                    bIsEventTraceEnabled, bPeriodic);
            }
        }
    }
    else
    {
        LastTraceTime = -1.0;
        for (FKMAppendageChainState& state : RuntimeChains)
        {
            state.bIsPreviousTraceContact = false;
            state.bIsPreviousTraceSupport = false;
            state.LastTraceEvents = 0;
        }
    }

    // Avoid duplicate sampling when the previous evaluation used the direct
    // game-thread path. A change to parallel evaluation may have one cache miss.
    if (bIsSameFrameCollisionEnabled == true && bIsUsingSameFrameCollision == true)
    {
        return;
    }

    const FTransform meshWorld = mesh->GetComponentTransform();
    const FAppendageSceneQuery query(*mesh, CollisionRadius, bIsTraceComplex, bIsDrawCollisionDebug, bIsWorldDynamicCollisionEnabled);

    for (FKMAppendageChainState& state : RuntimeChains)
    {
        if (state.bHasPose == false || state.ControlWeight <= UE_SMALL_NUMBER)
        {
            continue;
        }

        if (Mode == EKMAppendageMode::Procedural && state.RelaxGroundRequest.bIsValid == true)
        {
            SampleRelaxGround(query, state, meshWorld);
        }

        const FVector lead = bIsCachedMotionPredictionEnabled == true ?
            CacheLead(state, meshWorld) : FVector::ZeroVector;
        if (state.Trace.bIsSampling == true)
        {
            state.Trace.CacheLeadDistance = lead.Size();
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
            if (query.Sweep(start, end, visibleHit,
                GetTraceLink(state, linkIndex), EKMAppendageTraceStage::CachedVisible) == true)
            {
                RecordContact(link.VisibleContact, visibleHit, start);
            }

            if (FVector::DistSquared(end, probeEnd) > FMath::Square(0.05))
            {
                FHitResult desiredHit;
                if (query.Sweep(start, probeEnd, desiredHit,
                    GetTraceLink(state, linkIndex), EKMAppendageTraceStage::CachedDesired) == true)
                {
                    RecordContact(link.DesiredContact, desiredHit, start);
                }
            }
            if (bIsCachedMotionPredictionEnabled == true)
            {
                SampleCachedMotion(query, state, linkIndex, start, end, probeEnd, lead);
            }
        }
        if (bIsPersistentContactEnabled == true)
        {
            SamplePersistentSupport(query, state, meshWorld, state.Positions[0],
                FMath::Clamp(static_cast<double>(ContactSupportDistance), 0.1, 20.0));
        }
        if (bIsCachedMotionPredictionEnabled == true)
        {
            SampleCachedSurface(query, state, meshWorld, lead);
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

    if (state.Trace.bIsSampling == true)
    {
        FKMAppendageChainTrace& trace = state.Trace;
        ++trace.EvaluationCount;
        trace.bIsDirect = sameFrameMesh != nullptr && Mode != EKMAppendageMode::Animation;
        trace.Mode = static_cast<int32>(Mode);
        trace.DeltaSeconds = deltaTime;
        trace.Alpha = static_cast<double>(Alpha);
        trace.ActualAlpha = static_cast<double>(ActualAlpha);
        trace.Radius = static_cast<double>(FMath::Max(0.1f, CollisionRadius));
        trace.bIsTraceComplex = bIsTraceComplex;
        trace.bIsWorldDynamicCollisionEnabled = bIsWorldDynamicCollisionEnabled;
        trace.MeshWorld = meshWorld;
        if (state.bHasPose == true)
        {
            trace.PreviousPositions = state.Positions;
        }
    }
    for (int32 index = 0; index < count; ++index)
    {
        state.Input[index] = output.Pose.GetComponentSpaceTransform(state.Bones[index]);
        state.ContactInfluences[index] = 0.0;
    }
    state.ContactPlanes.Reset();
    state.bIsPersistentContactEnabled = bIsPersistentContactEnabled;
    state.bIsCurvatureDistributionEnabled = bIsCurvatureDistributionEnabled;
    state.bIsTransitionDampingEnabled = bIsTransitionDampingEnabled;
    state.ContactSupportDistance = FMath::Clamp(static_cast<double>(ContactSupportDistance), 0.1, 20.0);
    state.ContactDampingResponse = FMath::Clamp(static_cast<double>(ContactDampingResponse), 1.0, 60.0);
    state.ContactFrameSeconds = FMath::Max(0.0, deltaTime);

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

    const FAppendageMotionProfile profile;
    const bool bWide = Mode == EKMAppendageMode::Procedural;
    FAppendageExplorationFrame relaxFrame;
    int32 relaxFrameSource = INDEX_NONE;
    FQuat explorationHeadWorld = FQuat::Identity;
    const double chainLengthWorld = state.Exploration.ChainLengthWorld;
    if (bWide == true)
    {
        const FTransform head = state.HeadParentBone.GetInt() != INDEX_NONE ?
            output.Pose.GetComponentSpaceTransform(state.HeadParentBone) : state.Input[0];
        const FQuat headRotation = head.GetRotation();
        explorationHeadWorld = (meshWorld.GetRotation() * headRotation).GetNormalized();
        FVector outwardHint = anchor - head.GetLocation();
        double bestDistance = 0.0;
        // Both roots share the head, so derive the outward half-space from
        // their actual positions rather than relying on left/right names.
        for (int32 otherIndex = 0; otherIndex < RuntimeChains.Num(); ++otherIndex)
        {
            const FKMAppendageChainState& other = RuntimeChains[otherIndex];
            if (otherIndex == chainIndex || other.Bones.Num() < 2 ||
                other.HeadParentBone != state.HeadParentBone)
            {
                continue;
            }
            const FVector otherAnchor = output.Pose.GetComponentSpaceTransform(other.Bones[0]).GetLocation();
            const FVector separation = anchor - otherAnchor;
            const double distance = separation.SizeSquared();
            if (distance > bestDistance)
            {
                bestDistance = distance;
                outwardHint = separation;
            }
        }

        // All motion states share the anatomical head/surface frame.
        const FVector referenceForward = headRotation.RotateVector(state.RelaxReferenceForwardLocal);
        const FVector referenceOutward = headRotation.RotateVector(state.RelaxReferenceOutwardLocal);
        FVector relaxForward = referenceForward;
        FVector relaxUp = meshWorld.InverseTransformVectorNoScale(FVector::UpVector);
        relaxFrameSource = 0; // Reference preview
        if (bHasRelaxMoverFrame == true)
        {
            relaxForward = meshWorld.InverseTransformVectorNoScale(RelaxHeadForwardWorld);
            relaxUp = meshWorld.InverseTransformVectorNoScale(RelaxSurfaceNormalWorld);
            relaxFrameSource = 1; // SegmentMover
        }
        else if (bIsAutoHeadFrameEnabled == false)
        {
            relaxForward = headRotation.RotateVector(SafeDirection(HeadForwardAxis, FVector::ForwardVector));
            relaxFrameSource = 2; // Manual forward, world ground up
        }
        relaxFrame = MakeRelaxFrame(relaxForward, relaxUp, outwardHint,
            referenceForward, referenceOutward, chainIndex);
    }

    const bool bRelaxProbe = bWide;
    const double rangeScale = SharedExploration.MotionRangeScale;
    const double speedScale = bWide == true ? SharedExploration.MotionSpeedScale : 1.0;
    double chainLength = 0.0;
    double traversedLength = 0.0;
    FAppendageRelaxCurve relaxCurve;
    FVector relaxGoalCS = anchor;
    bool bGroundGuided = false;
    state.RelaxGroundRequest = FKMAppendageRelaxGroundRequest{};
    if (bRelaxProbe == true)
    {
        for (int32 index = 1; index < count; ++index)
        {
            chainLength += FVector::Distance(state.Input[index].GetLocation(), state.Input[index - 1].GetLocation());
        }
        AdvanceRelaxProbe(state.RelaxProbe, chainIndex, deltaTime, state.Exploration.TravelRate, speedScale);
        if (IsRelaxGroundPhase(state.RelaxProbe) &&
            chainLength > UE_SMALL_NUMBER)
        {
            FKMAppendageRelaxGroundRequest& request = state.RelaxGroundRequest;
            request.bIsValid = true;
            request.Cycle = state.RelaxProbe.Cycle;
            request.ChainLength = chainLength;
            request.Anchor = anchor;
            request.Forward = relaxFrame.Forward;
            request.Outward = relaxFrame.Outward;
            request.Up = relaxFrame.Up;
            request.Target = ScaleProbeTarget(state.RelaxProbe.Target, state.RelaxProbe.NearSide, rangeScale);
            if (sameFrameMesh != nullptr)
            {
                const FAppendageSceneQuery query(*sameFrameMesh, CollisionRadius, bIsTraceComplex,
                    bIsDrawCollisionDebug, bIsWorldDynamicCollisionEnabled);
                SampleRelaxGround(query, state, meshWorld);
            }
        }
        else
        {
            state.RelaxGroundSample = FKMAppendageRelaxGroundSample{};
        }
        const FVector target = ResolveRelaxTarget(state.RelaxProbe, relaxFrame, state.RelaxGroundSample,
            meshWorld, anchor, chainLength, chainLengthWorld, FMath::Max(0.1f, CollisionRadius),
            deltaTime * speedScale, rangeScale, bGroundGuided);
        BuildScaledProbeCurve(target, state.RelaxProbe.NearSide, rangeScale, relaxCurve);
        relaxGoalCS = anchor + RelaxFrameVector(relaxFrame, target) * chainLength;
    }
    else
    {
        state.RelaxProbe = FKMAppendageRelaxProbeState{};
        state.RelaxGroundSample = FKMAppendageRelaxGroundSample{};
    }

    // Keep the relaxed hook responsive, with extra tracking for a surface.
    // Never copy the solver-corrected pose into the animation filter.
    FAppendageMotionProfile followProfile = profile;
    const double groundFollow = bGroundGuided == true ? 1.0 : 0.0;
    const double relaxFollow = bRelaxProbe == true ? FMath::Max(groundFollow, 0.45) : 0.0;
    followProfile.RootHeadResponse = FMath::Lerp(profile.RootHeadResponse, 15.0, relaxFollow);
    followProfile.TipHeadResponse = FMath::Lerp(profile.TipHeadResponse, 13.0, relaxFollow);
    // Scale only animation tracking, not head inertia or world collision timing.
    followProfile.RootMotionResponse = FMath::Lerp(profile.RootMotionResponse, 40.0, relaxFollow) * speedScale;
    followProfile.TipMotionResponse = FMath::Lerp(profile.TipMotionResponse, 36.0, relaxFollow) * speedScale;

    if (state.Trace.bIsSampling == true)
    {
        FKMAppendageChainTrace& trace = state.Trace;
        trace.RelaxProbePhase = bRelaxProbe == true ? static_cast<int32>(state.RelaxProbe.Phase) : INDEX_NONE;
        trace.RelaxProbeProgress = bRelaxProbe == true ?
            state.RelaxProbe.PhaseSeconds / state.RelaxProbe.PhaseDuration : 0.0;
        trace.RelaxProbeTarget = bRelaxProbe == true ? state.RelaxProbe.FilteredTarget : FVector::ZeroVector;
        trace.bIsRelaxTipContact = false;
        trace.RelaxProbeFreeError = 0.0;
        trace.RelaxProbeFinalError = 0.0;
        trace.bIsRelaxGroundFound = state.RelaxGroundSample.bIsValid;
        trace.bIsRelaxGroundGuided = bGroundGuided;
        trace.RelaxGroundGap = 0.0;
        trace.RelaxRootPitch = 0.0;
        trace.RelaxTipPitch = 0.0;
        trace.RelaxTipHeight = 0.0;
        trace.RelaxUpWorld = bRelaxProbe == true ?
            meshWorld.TransformVectorNoScale(relaxFrame.Up).GetSafeNormal() : FVector::ZeroVector;
        trace.RelaxForwardWorld = bRelaxProbe == true ?
            meshWorld.TransformVectorNoScale(relaxFrame.Forward).GetSafeNormal() : FVector::ZeroVector;
        trace.RelaxFrameSource = relaxFrameSource;
        trace.bIsWideExploration = bWide;
        trace.ShapeWeight = bWide == true ? ExplorationShapeWeight(state.Exploration.ContactAnimationWeight) : 1.0;
        trace.RootWorldSpeed = bWide == true ? state.Exploration.RootWorldSpeed : 0.0;
        trace.TravelRate = bWide == true ? SharedExploration.TravelRate : 1.0;
        trace.MotionClockRate = bWide == true ? SharedExploration.MotionClockRate : 0.0;
        trace.FreeSagittalAngle = 0.0;
        trace.FinalSagittalAngle = 0.0;
        trace.FreeLateralRatio = 0.0;
        trace.TipRelativeSpeed = 0.0;
        trace.FreeTotalBend = 0.0;
        trace.FinalTotalBend = 0.0;
        trace.FreeRootMidAngle = 0.0;
        trace.FreeMidTipAngle = 0.0;
        trace.MotionState = bWide ? static_cast<int32>(MotionState) : INDEX_NONE;
        trace.MotionRangeScale = bWide == true ? rangeScale : 0.0;
        trace.MotionSpeedScale = bWide == true ? speedScale : 0.0;
        trace.WavePhase = bWide == true ? SharedExploration.ShapePhase : 0.0;
        trace.SweepPhase = bWide == true ? SharedExploration.SweepPhase : 0.0;
        trace.MaxAppliedRollDegrees = 0.0;
        trace.ExplorationForward = bWide == true ? relaxFrame.Forward : FVector::ZeroVector;
        trace.ExplorationOutward = bWide == true ? relaxFrame.Outward : FVector::ZeroVector;
        trace.ExplorationUp = bWide == true ? relaxFrame.Up : FVector::ZeroVector;
        trace.RequestedTipYaw = 0.0;
        trace.FreeTipYaw = 0.0;
        trace.FinalTipYaw = 0.0;
        trace.RootFollowLag = 0.0;
        trace.TipFollowLag = 0.0;
    }

    FQuat aim = FQuat::Identity;
    if (Mode == EKMAppendageMode::Target && TargetWorldLocation.ContainsNaN() == false)
    {
        const FVector target = (meshWorld.InverseTransformPosition(TargetWorldLocation) - anchor).GetSafeNormal();
        if (target.IsNearlyZero() == false)
        {
            aim = FQuat::FindBetweenNormals(forward, target);
        }
    }

    const bool bPassThrough = bProcedural == false && state.ControlWeight <= UE_SMALL_NUMBER;
    if (bPassThrough == true)
    {
        state.SideLocks.Reset();
    }
    if (state.Trace.bIsSampling == true)
    {
        state.Trace.bIsPassThrough = bPassThrough;
    }
    state.DesiredPositions[0] = anchor;

    // First compute the intended pose. Relax can choose a goal from prior
    // contacts, but solver-corrected positions never overwrite DirectionWorld.
    for (int32 linkIndex = 0; linkIndex < state.Links.Num(); ++linkIndex)
    {
        FKMAppendageLinkState& link = state.Links[linkIndex];
        const FVector offset = state.Input[linkIndex + 1].GetLocation() - state.Input[linkIndex].GetLocation();
        const double length = offset.Size();
        const FVector direction = offset.GetSafeNormal();
        const FVector inputWorld = meshWorld.TransformVectorNoScale(direction).GetSafeNormal();
        const double fraction = static_cast<double>(linkIndex + 1) / state.Links.Num();
        state.Lengths[linkIndex] = length;
        const double arcStart = traversedLength;
        traversedLength += length;

        if (bPassThrough == true || length <= UE_SMALL_NUMBER)
        {
            link = FKMAppendageLinkState();
            link.DirectionWorld = inputWorld;
            state.DesiredPositions[linkIndex + 1] = state.DesiredPositions[linkIndex] + offset;
            continue;
        }

        FVector desired = direction;
        const double wideFraction = state.Links.Num() > 1 ? static_cast<double>(linkIndex) /
            static_cast<double>(state.Links.Num() - 1) : 1.0;
        if (bWide == true)
        {
            if (chainLength > UE_SMALL_NUMBER)
            {
                const double sideBias = chainIndex % 2 == 0 ? -1.0 : 1.0;
                desired = RelaxProbeDirection(relaxCurve, relaxFrame, arcStart / chainLength,
                    traversedLength / chainLength, SharedExploration.ShapePhase, sideBias,
                    FMath::Max(state.Exploration.ContactAnimationWeight, groundFollow * 0.9), rangeScale);
            }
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
        if (bWide == true)
        {
            link.DirectionWorld = FollowExplorationMotion(link, explorationHeadWorld, desiredWorld,
                link.DirectionWorld, wideFraction, SharedExploration.TravelRate, deltaTime, followProfile);
        }
        else
        {
            link.bHasExplorationHistory = false;
            const double response = FMath::Lerp(FollowResponse, FollowResponse * 0.5, fraction);
            link.DirectionWorld = BlendDirection(link.DirectionWorld, desiredWorld, ResponseAlpha(response, deltaTime));
        }
        if (bWide == true && linkIndex > 0 && state.Lengths[linkIndex - 1] > UE_SMALL_NUMBER)
        {
            const FVector previousInput = (state.Input[linkIndex].GetLocation() -
                state.Input[linkIndex - 1].GetLocation()).GetSafeNormal();
            const double inputBend = FMath::RadiansToDegrees(FMath::Acos(
                FMath::Clamp(FVector::DotProduct(previousInput, direction), -1.0, 1.0)));
            const double probeJointLimit = FMath::Clamp(140.0 /
                FMath::Max(1.0, static_cast<double>(state.Links.Num() - 1)), 38.0, 58.0);
            const double jointLimit = probeJointLimit;
            link.DirectionWorld = LimitExplorationBend(state.Links[linkIndex - 1].DirectionWorld,
                link.DirectionWorld, FMath::Max(jointLimit, inputBend + 4.0));
            // Keep the clamped free pose in animation history (never feed
            // environment-solver corrections back into this state).
            link.ExplorationLocalDirection = link.ExplorationHeadWorld.UnrotateVector(link.DirectionWorld).GetSafeNormal();
        }
        if (bWide == true && state.Trace.bIsSampling == true)
        {
            const double lag = DirectionAngleDegrees(link.DirectionWorld, desiredWorld);
            if (linkIndex == 0)
            {
                state.Trace.RootFollowLag = lag;
            }
            if (linkIndex == state.Links.Num() - 1)
            {
                state.Trace.TipFollowLag = lag;
                state.Trace.RequestedTipYaw = SignedExplorationYaw(relaxFrame, desired);
            }
        }

        const FVector solvedDirection = meshWorld.InverseTransformVectorNoScale(link.DirectionWorld).GetSafeNormal();
        const FVector blended = BlendDirection(direction, solvedDirection, state.ControlWeight);
        state.DesiredPositions[linkIndex + 1] = state.DesiredPositions[linkIndex] + blended * length;
    }

    state.Positions = state.DesiredPositions;

    if (bWide == true && state.Trace.bIsSampling == true)
    {
        const FVector freeChord = state.DesiredPositions.Last() - anchor;
        const FVector rootWorld = meshWorld.TransformPosition(anchor);
        const FVector freeTipWorld = meshWorld.TransformPosition(state.DesiredPositions.Last());
        const FVector lateralWorld = meshWorld.TransformVectorNoScale(relaxFrame.Outward).GetSafeNormal();
        state.Trace.FreeTipYaw = SignedExplorationYaw(relaxFrame, freeChord);
        state.Trace.FreeSagittalAngle = SignedSagittalAngle(relaxFrame, freeChord);
        state.Trace.FreeLateralRatio = FMath::Abs(FVector::DotProduct(freeTipWorld - rootWorld, lateralWorld)) /
            FMath::Max(chainLengthWorld, static_cast<double>(UE_SMALL_NUMBER));
        if (state.bHasPose == true && state.PreviousFreeWorldPositions.Num() == count && deltaTime > UE_SMALL_NUMBER)
        {
            state.Trace.TipRelativeSpeed = ((freeTipWorld - rootWorld) -
                (state.PreviousFreeWorldPositions.Last() - state.PreviousFreeWorldPositions[0])).Size() / deltaTime;
        }
        state.Trace.FreeTotalBend = TotalJointBendDegrees(state.DesiredPositions);
        const int32 middleLink = (state.Links.Num() - 1) / 2;
        const FVector rootTangent = state.DesiredPositions[1] - anchor;
        const FVector middleTangent = state.DesiredPositions[middleLink + 1] - state.DesiredPositions[middleLink];
        const FVector tipTangent = state.DesiredPositions.Last() - state.DesiredPositions[count - 2];
        state.Trace.FreeRootMidAngle = DirectionAngleDegrees(rootTangent, middleTangent);
        state.Trace.FreeMidTipAngle = DirectionAngleDegrees(middleTangent, tipTangent);
    }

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
            const FAppendageSceneQuery query(*sameFrameMesh, CollisionRadius, bIsTraceComplex, bIsDrawCollisionDebug, bIsWorldDynamicCollisionEnabled);
            ClearActiveContacts(state);
            if (bIsPersistentContactEnabled == true)
            {
                SamplePersistentSupport(query, state, meshWorld, anchor, state.ContactSupportDistance);
            }
            ScanCurrentSeed(query, meshWorld, state);
            if (state.Trace.bIsSampling == true)
            {
                state.Trace.SeedPositions = state.Positions;
            }
            BuildContactPlanes(state, meshWorld, true, deltaTime, bIsWorldDynamicCollisionEnabled, FMath::Max(0.1f, CollisionRadius));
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
                    BuildContactPlanes(state, meshWorld, true, 0.0, bIsWorldDynamicCollisionEnabled, FMath::Max(0.1f, CollisionRadius));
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
            BuildContactPlanes(state, meshWorld, true, 0.0, bIsWorldDynamicCollisionEnabled, FMath::Max(0.1f, CollisionRadius));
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
            BuildContactPlanes(state, meshWorld, bProcedural, deltaTime, bIsWorldDynamicCollisionEnabled, FMath::Max(0.1f, CollisionRadius));
            SolveContactChain(state);
        }

    }

    MeasurePlaneViolations(state);
    if (bRelaxProbe == true)
    {
        CaptureRelaxTipContact(state, meshWorld, FMath::Max(0.1f, CollisionRadius));
        if (state.Trace.bIsSampling == true)
        {
            state.Trace.bIsRelaxTipContact = state.RelaxProbe.bHasTipContact;
            const FVector goalWorld = meshWorld.TransformPosition(relaxGoalCS);
            state.Trace.RelaxProbeFreeError = FVector::Distance(
                meshWorld.TransformPosition(state.DesiredPositions.Last()), goalWorld);
            const FVector tipWorld = meshWorld.TransformPosition(state.Positions.Last());
            state.Trace.RelaxProbeFinalError = FVector::Distance(tipWorld, goalWorld);
            const FVector rootTangent = (state.Positions[1] - anchor).GetSafeNormal();
            const FVector tipTangent = (state.Positions.Last() - state.Positions[count - 2]).GetSafeNormal();
            state.Trace.RelaxRootPitch = SignedSagittalAngle(relaxFrame, rootTangent);
            state.Trace.RelaxTipPitch = SignedSagittalAngle(relaxFrame, tipTangent);
            state.Trace.RelaxTipHeight = FVector::DotProduct(state.Positions.Last() - anchor, relaxFrame.Up) /
                FMath::Max(chainLength, static_cast<double>(UE_SMALL_NUMBER));
            if (bGroundGuided == true)
            {
                state.Trace.RelaxGroundGap = FVector::DotProduct(tipWorld - state.RelaxGroundSample.PointWorld,
                    state.RelaxGroundSample.NormalWorld);
            }
        }
    }
    if (bWide == true && state.Trace.bIsSampling == true)
    {
        state.Trace.FinalTipYaw = SignedExplorationYaw(relaxFrame, state.Positions.Last() - anchor);
        state.Trace.FinalSagittalAngle = SignedSagittalAngle(relaxFrame, state.Positions.Last() - anchor);
        state.Trace.FinalTotalBend = TotalJointBendDegrees(state.Positions);
    }

    // Emit coherent component-space positions and rotations. The free-motion
    // probe starts at the corrected predecessor and points in the free direction.
    FQuat lastDelta = FQuat::Identity;
    FQuat lastRoll = FQuat::Identity;
    for (int32 linkIndex = 0; linkIndex < state.Links.Num(); ++linkIndex)
    {
        const FVector freeOffset = state.DesiredPositions[linkIndex + 1] - state.DesiredPositions[linkIndex];
        state.ProbeEnds[linkIndex] = state.Positions[linkIndex] + freeOffset;

        if (bPassThrough == true)
        {
            if (state.Trace.bIsSampling == true)
            {
                state.Trace.OutputRotations[linkIndex] = state.Input[linkIndex].GetRotation();
            }
            continue;
        }

        const FVector inputDirection = (state.Input[linkIndex + 1].GetLocation() -
            state.Input[linkIndex].GetLocation()).GetSafeNormal();
        const FVector solvedDirection = (state.Positions[linkIndex + 1] - state.Positions[linkIndex]).GetSafeNormal();
        FKMAppendageLinkState& link = state.Links[linkIndex];
        double targetRoll = 0.0;
        if (bWide == true)
        {
            const double fraction = state.Links.Num() > 1 ? static_cast<double>(linkIndex) /
                static_cast<double>(state.Links.Num() - 1) : 1.0;
            const double sideBias = chainIndex % 2 == 0 ? -1.0 : 1.0;
            const double localContact = FMath::Max(state.ContactInfluences[linkIndex], state.ContactInfluences[linkIndex + 1]);
            const double contact = FMath::Clamp(FMath::Max(localContact, state.Exploration.ContactAnimationWeight), 0.0, 1.0);
            targetRoll = ExplorationRoll(SharedExploration, fraction, profile, sideBias) *
                (1.0 - contact) * 0.35;
        }
        link.ExplorationRollDegrees = FMath::Lerp(link.ExplorationRollDegrees, targetRoll,
            ResponseAlpha(20.0 * speedScale, FMath::Max(0.0, deltaTime)));
        const double appliedRoll = link.ExplorationRollDegrees * state.ControlWeight;
        if (!inputDirection.IsNearlyZero() && !solvedDirection.IsNearlyZero())
        {
            lastDelta = FQuat::FindBetweenNormals(inputDirection, solvedDirection);
            // Twist about the solved tangent, never displace the corrected chain.
            lastRoll = FQuat(solvedDirection, FMath::DegreesToRadians(appliedRoll));
        }
        if (state.Trace.bIsSampling == true)
        {
            state.Trace.MaxAppliedRollDegrees = FMath::Max(state.Trace.MaxAppliedRollDegrees, FMath::Abs(appliedRoll));
        }

        FTransform transform = state.Input[linkIndex];
        transform.SetLocation(state.Positions[linkIndex]);
        transform.SetRotation((lastRoll * lastDelta * transform.GetRotation()).GetNormalized());
        if (state.Trace.bIsSampling == true)
        {
            state.Trace.OutputRotations[linkIndex] = transform.GetRotation();
        }
        outBoneTransforms.Emplace(state.Bones[linkIndex], transform);
    }

    if (bPassThrough == false)
    {
        FTransform tip = state.Input.Last();
        tip.SetLocation(state.Positions.Last());
        tip.SetRotation((lastRoll * lastDelta * tip.GetRotation()).GetNormalized());
        if (state.Trace.bIsSampling == true)
        {
            state.Trace.OutputRotations.Last() = tip.GetRotation();
        }
        outBoneTransforms.Emplace(state.Bones.Last(), tip);
    }
    else if (state.Trace.bIsSampling == true)
    {
        state.Trace.OutputRotations.Last() = state.Input.Last().GetRotation();
    }
    UpdateSupportMotionDiagnostics(state, meshWorld);
    state.PreviousInputWorldPositions.SetNum(count);
    state.PreviousFreeWorldPositions.SetNum(count);
    for (int32 index = 0; index < count; ++index)
    {
        state.PreviousInputWorldPositions[index] = meshWorld.TransformPosition(state.Input[index].GetLocation());
        state.PreviousFreeWorldPositions[index] = meshWorld.TransformPosition(state.DesiredPositions[index]);
        state.PreviousWorldPositions[index] = meshWorld.TransformPosition(state.Positions[index]);
    }
    for (int32 linkIndex = 0; linkIndex < state.Links.Num(); ++linkIndex)
    {
        const FVector direction = (state.Positions[linkIndex + 1] - state.Positions[linkIndex]).GetSafeNormal();
        const FVector relativeDirection = rootRotation.UnrotateVector(direction);
        if (state.Trace.bIsSampling == true && state.bHasPose == true)
        {
            state.Trace.Links[linkIndex].PreviousDirectionDeltaDegrees =
                DirectionAngleDegrees(state.PreviousRootLocalDirections[linkIndex], relativeDirection);
        }
        state.PreviousRootLocalDirections[linkIndex] = relativeDirection;
        state.PreviousContactInfluences[linkIndex] = FMath::Max(
            state.ContactInfluences[linkIndex], state.ContactInfluences[linkIndex + 1]);
    }
    if (state.Trace.bIsSampling == true)
    {
        state.Trace.bIsPending = true;
    }
    state.PreviousMeshWorld = meshWorld;
    state.bHasPose = true;
}

void FKMAnimNode_Appendage::EvaluateSkeletalControl_AnyThread(
    FComponentSpacePoseContext& output, TArray<FBoneTransform>& outBoneTransforms)
{
    const double deltaTime = PendingDeltaTime;
    PendingDeltaTime = 0.0;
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
                link.SupportContact = FKMAppendageContactState();
            }
        }
    }
    bIsUsingSameFrameCollision = bUseSameFrame;

    if (Mode == EKMAppendageMode::Procedural)
    {
        const FAppendageMotionProfile profile;
        for (FKMAppendageChainState& state : RuntimeChains)
        {
            const int32 count = state.Bones.Num();
            if (count < 2)
            {
                continue;
            }
            FKMAppendageExplorationState& exploration = state.Exploration;
            FVector previous = output.Pose.GetComponentSpaceTransform(state.Bones[0]).GetLocation();
            const FVector rootWorld = meshWorld.TransformPosition(previous);
            exploration.ChainLengthWorld = 0.0;
            for (int32 index = 1; index < count; ++index)
            {
                const FVector current = output.Pose.GetComponentSpaceTransform(state.Bones[index]).GetLocation();
                exploration.ChainLengthWorld += meshWorld.TransformVector(current - previous).Size();
                previous = current;
            }
            const bool bHasPrevious = state.bHasPose == true && state.PreviousWorldPositions.IsValidIndex(0) == true;
            UpdateExplorationTravel(exploration, rootWorld,
                bHasPrevious == true ? state.PreviousWorldPositions[0] : rootWorld, bHasPrevious,
                exploration.ChainLengthWorld, deltaTime, profile);
            UpdateExplorationContactWeight(state, deltaTime);
        }
        AdvanceSharedExploration(SharedExploration, RuntimeChains, MotionState, deltaTime, profile);
    }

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
                link.MotionContact.Weight > 0.5 || link.SupportContact.Weight > 0.5 ? 1 : 0;
        }
    }
    line += FString::Printf(TEXT(" (V1.25 Query=%s, Chains=%d, ContactLinks=%d, Unresolved=%d, InitialOverlap=%d)"),
        bIsUsingSameFrameCollision == true ? TEXT("SameFrameGT") : TEXT("Cached"),
        validChains, contacts, unresolved, initialOverlaps);
    debugData.AddDebugItem(line);
    ComponentPose.GatherDebugData(debugData);
}
