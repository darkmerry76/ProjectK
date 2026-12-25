#include "Component/KMSegmentSurfaceMovementMode.h"
#include "Component/KMSegmentMoverComponent.h"
#include "GameFramework/Actor.h"

#include "Components/CapsuleComponent.h"
#include "Components/SphereComponent.h"
#include "Engine/World.h"
#include "CollisionQueryParams.h"
#include "CollisionShape.h"
#include "Math/RotationMatrix.h"
#include "MoverDataModelTypes.h"
#include "MoverSimulationTypes.h"
#include "MoveLibrary/MovementUtils.h"
#include "MoveLibrary/MovementRecord.h"
#include "DrawDebugHelpers.h"

#include "HAL/PlatformTime.h"

namespace
{
    constexpr bool bEnableLegacySurfaceLogs = false;
}

const FName UKMSegmentSurfaceMovementMode::ModeName(TEXT("SegmentSurface"));
const FName UKMSegmentSurfaceMovementMode::WalkingMovementMode(TEXT("Walking"));
const FName UKMSegmentSurfaceMovementMode::UnsupportedMovementMode(TEXT("Falling"));

UKMSegmentSurfaceMovementMode::UKMSegmentSurfaceMovementMode()
{
    bSupportsAsync = false;
}

FKMSegmentCollisionQuery::FKMSegmentCollisionQuery(const UPrimitiveComponent& primitive, const AActor* ignored)
    : Primitive(primitive), World(primitive.GetWorld()),
      Params(SCENE_QUERY_STAT(KMSegmentCollision), false, primitive.GetOwner()),
      Responses(primitive.GetCollisionResponseToChannels())
{
    Params.AddIgnoredComponent(&primitive);
    if (ignored != nullptr)
    {
        Params.AddIgnoredActor(ignored);
    }
}

bool FKMSegmentCollisionQuery::TraceRaw(const FVector& from, const FVector& to, FHitResult& hit) const
{
    hit = FHitResult();
    return World != nullptr && World->LineTraceSingleByChannel(hit, from, to,
        Primitive.GetCollisionObjectType(), Params, Responses);
}

bool FKMSegmentCollisionQuery::SweepBlockedRaw(const FVector& from, const FVector& to, const FQuat& rotation,
    const FCollisionShape& shape, FHitResult& hit) const
{
    hit = FHitResult();
    return World == nullptr || (World->SweepSingleByChannel(hit, from, to, rotation,
        Primitive.GetCollisionObjectType(), shape, Params, Responses)
        && (hit.bBlockingHit == true || hit.bStartPenetrating == true));
}

bool FKMSegmentCollisionQuery::CanOrientRaw(const FVector& center, const FQuat& rotation, const FCollisionShape& shape) const
{
    return World != nullptr && World->OverlapBlockingTestByChannel(center, rotation,
        Primitive.GetCollisionObjectType(), shape, Params, Responses) == false;
}

bool FKMSegmentCollisionQuery::GetShape(const UPrimitiveComponent& primitive, FCollisionShape& outShape,
    double& outHalfHeight, double& outRadius)
{
    if (const UCapsuleComponent* capsule = Cast<UCapsuleComponent>(&primitive))
    {
        outRadius = capsule->GetScaledCapsuleRadius();
        outHalfHeight = capsule->GetScaledCapsuleHalfHeight();
        if (outRadius <= UE_SMALL_NUMBER || outHalfHeight < outRadius) return false;
        outShape = FCollisionShape::MakeCapsule(static_cast<float>(outRadius), static_cast<float>(outHalfHeight));
        return true;
    }
    if (const USphereComponent* sphere = Cast<USphereComponent>(&primitive))
    {
        outHalfHeight = outRadius = sphere->GetScaledSphereRadius();
        if (outRadius <= UE_SMALL_NUMBER) return false;
        outShape = FCollisionShape::MakeSphere(static_cast<float>(outRadius));
        return true;
    }
    return false;
}

namespace
{
    constexpr double SurfaceTolerance = 0.05;
    constexpr int32 MaxSurfaceIterations = 96;
    constexpr double MinFaceDot = 0.65;
    constexpr double UprightDot = 0.999;
    constexpr double SameFaceDot = 0.98;
    constexpr double StableSupportDot = 0.95;
    constexpr double CornerFaceDot = 0.995;
    constexpr double MinOuterCrossingDot = 0.25;
    constexpr int32 MaxProbeSamples = 10;

    bool HasMovementInput(const FCharacterDefaultInputs* inputs)
    {
        return inputs != nullptr && inputs->GetMoveInputType() != EMoveInputType::None
            && inputs->GetMoveInputType() != EMoveInputType::Invalid;
    }

    double GetStepSeconds(const FMoverTimeStep& timeStep)
    {
        return FMath::Max(0.0, static_cast<double>(timeStep.StepMs) * 0.001);
    }

    void WriteSyncState(FMoverDefaultSyncState& output, const FVector& location, const FRotator& orientation,
        const FVector& velocity = FVector::ZeroVector, const FVector& intent = FVector::ZeroVector)
    {
        output.SetTransforms_WorldSpace(location, orientation, velocity, FVector::ZeroVector, nullptr, NAME_None);
        output.MoveDirectionIntent = intent;
    }

    FVector UnitTangent(const FVector& value, const FVector& normal)
    {
        return FVector::VectorPlaneProject(value, normal).GetSafeNormal();
    }

    FVector TransportTangent(const FVector& tangent, const FVector& from, const FVector& to)
    {
        return UnitTangent(FQuat::FindBetweenNormals(from,to).RotateVector(tangent),to);
    }
    bool DistanceToSurfacePlane(const FVector& position, const FVector& tangent,
        const FVector& surfacePoint, const FVector& surfaceNormal,
        double clearance, double& outDistance)
    {
        const double denominator=FVector::DotProduct(tangent,surfaceNormal);
        if (FMath::Abs(denominator)<0.10) return false;
        outDistance=(clearance-FVector::DotProduct(position-surfacePoint,surfaceNormal))/denominator;
        return FMath::IsFinite(outDistance);
    }

    UPrimitiveComponent* GetQueryPrimitive(USceneComponent* updated)
    {
        UPrimitiveComponent* primitive = Cast<UPrimitiveComponent>(updated);
        return IsInGameThread() == true && primitive != nullptr && primitive->GetWorld() != nullptr
            && primitive->IsQueryCollisionEnabled() == true ? primitive : nullptr;
    }

    double GetEntryDistance(double travelDistance)
    {
        return FMath::Max(static_cast<double>(UKMSegmentSurfaceMovementMode::EntryLookAhead),
            travelDistance + UKMSegmentSurfaceMovementMode::MaxSubstepDistance);
    }

    struct FSurfaceQuery : FKMSegmentCollisionQuery
    {
        UPrimitiveComponent& UpdatedPrimitive;
        const bool bDrawDebug;
        FCollisionShape Shape;
        double Clearance = 0.0;
        double FootprintRadius = 0.0;
        static constexpr double Skin = UKMSegmentSurfaceMovementMode::SurfaceSkin;
        double Reach = UKMSegmentSurfaceMovementMode::SurfaceProbeReach;
        const double CorrectionSpeed;
        const double MinTurnDot;
        inline static const double ClimbDot = FMath::Cos(FMath::DegreesToRadians(
            static_cast<double>(UKMSegmentSurfaceMovementMode::MinClimbAngle)));
        bool bIsValid = false;

        double Inset() const
        {
            return FMath::Min(Clearance, static_cast<double>(UKMSegmentSurfaceMovementMode::MaxSubstepDistance) * 2.0);
        }

        double Gap(const FVector& center, const FHitResult& hit, const FVector& normal) const
        {
            return FVector::DotProduct(center - hit.ImpactPoint, normal) - Clearance;
        }
        mutable const TCHAR* LastProbeReason=TEXT("NoQuery");
        FSurfaceQuery(UPrimitiveComponent& primitive, const UKMSegmentSurfaceMovementMode& mode, bool bDraw)
            : FKMSegmentCollisionQuery(primitive), UpdatedPrimitive(primitive),
              bDrawDebug(bDraw), CorrectionSpeed(FMath::Max(1.0, static_cast<double>(mode.MaxMoveSpeed))), MinTurnDot(FMath::Cos(FMath::DegreesToRadians(
                FMath::Clamp(static_cast<double>(mode.MaxSurfaceTurnAngle), 1.0, 120.0))))
        {
            double halfHeight = 0.0;
            bIsValid = GetShape(primitive, Shape, halfHeight, FootprintRadius);
            Clearance = halfHeight + Skin;
            Reach = FMath::Max(Reach, halfHeight);
        }

        bool IsEligibleHit(const FHitResult& hit) const
        {
            if (hit.bBlockingHit==false) { LastProbeReason=TEXT("NoBlockingHit");return false; }
            if (hit.bStartPenetrating) { LastProbeReason=TEXT("StartPenetrating");return false; }
            const UPrimitiveComponent* hitComponent=hit.GetComponent();
            if (hitComponent==nullptr) { LastProbeReason=TEXT("NoHitComponent");return false; }
            if (hitComponent->Mobility == EComponentMobility::Movable)
            {
                LastProbeReason=TEXT("MovableSurfaceRejected");return false;
            }
            if (hitComponent->GetCollisionResponseToChannel(Primitive.GetCollisionObjectType())!=ECR_Block
                || Primitive.GetCollisionResponseToChannel(hitComponent->GetCollisionObjectType())!=ECR_Block)
            {
                LastProbeReason=TEXT("CollisionResponseRejected");return false;
            }
            LastProbeReason=TEXT("HitAccepted");
            return true;
        }

        void DrawProbe(const FVector& start,const FVector& end,const FHitResult& hit,
            bool bValid,bool bSweep) const
        {
#if ENABLE_DRAW_DEBUG
            if (bDrawDebug==false) return;
            const FColor color=bValid?(bSweep?FColor::Cyan:FColor::Green)
                :(hit.bBlockingHit?FColor::Orange:FColor::Red);
            DrawDebugLine(World,start,end,color,false,0.0f,0,bSweep?3.f:1.5f);
            if (hit.bBlockingHit)
            {
                DrawDebugPoint(World,hit.ImpactPoint,8.f,color,false,0.f);
                DrawDebugLine(World,hit.ImpactPoint,hit.ImpactPoint+hit.ImpactNormal*35.0,color,false,0.f,0,2.f);
            }
#endif
        }

        bool Trace(const FVector& start, const FVector& end, FHitResult& outHit) const
        {
            const bool bHit = TraceRaw(start, end, outHit);
            if (bHit==false) LastProbeReason=TEXT("NoBlockingHit");
            const bool bValid=bHit && IsEligibleHit(outHit);
            DrawProbe(start,end,outHit,bValid,false);
            return bValid;
        }
        bool SweepBlocked(const FVector& start,const FVector& end,const FQuat& rotation,
            FHitResult& outHit) const
        {
            const bool bBlocked = SweepBlockedRaw(start, end, rotation, Shape, outHit);
            DrawProbe(start,end,outHit,bBlocked==false,true);
            return bBlocked;
        }

        bool FindLocalContact(const FVector& center, const FVector& normal, const FQuat& rotation,
            FHitResult& outHit, double& outCorrection) const
        {
            const double distance = UKMSegmentSurfaceMovementMode::MaxSubstepDistance + Skin;
            const FVector end = center - normal * distance;
            const auto TryContact = [&](const FVector& start)
            {
                if (SweepBlocked(start, end, rotation, outHit) == false || IsEligibleHit(outHit) == false)
                {
                    return false;
                }
                if (FMath::Max(FVector::DotProduct(outHit.ImpactNormal, normal),
                    FVector::DotProduct(outHit.Normal, normal)) < MinFaceDot)
                {
                    return false;
                }
                outCorrection = FVector::DotProduct(outHit.Location - center, normal) + Skin;
                return FMath::Abs(outCorrection) <= distance + Skin;
            };
            return TryContact(center) == true || TryContact(center + normal * Skin) == true;
        }

        bool TraceAligned(const FVector& start, const FVector& end, const FVector& normal,
            double minDot, FHitResult& outHit) const
        {
            return Trace(start, end, outHit) && FVector::DotProduct(outHit.ImpactNormal, normal) >= minDot;
        }

        bool Support(const FVector& center, const FVector& normal, FHitResult& outHit,
            double extraReach = 0.0, double minDot = MinFaceDot) const
        {
            return TraceAligned(center + normal * Skin, center - normal * (Clearance + Reach + extraReach),
                normal, FMath::Max(MinFaceDot, minDot), outHit);
        }

        bool SupportOnPlane(const FVector& center, const FVector& sample, const FVector& normal,
            double minDot, double gapTolerance, FHitResult& outHit) const
        {
            return Support(sample, normal, outHit, 0.0, minDot)
                && FMath::Abs(Gap(center, outHit, normal)) <= gapTolerance;
        }

        bool CanOrient(const FVector& center, const FQuat& rotation) const
        {
            return CanOrientRaw(center, rotation, Shape);
        }
    };

    bool SupportAcrossOuterEdge(const FSurfaceQuery& query,const FVector& center,
        const FVector& sourceNormal,const FVector& normal,const FVector& heading, FHitResult& outHit)
    {
        const double clearance = query.Clearance;
        const FVector projected=FVector::VectorPlaneProject(sourceNormal,normal);
        const double projectedSize=projected.Size();
        if (projectedSize<=0.10) return false;
        const FVector across=-projected/projectedSize;
        if (FVector::DotProduct(across,heading)<=0.10) return false;
        const double alignment=FMath::Clamp(FVector::DotProduct(sourceNormal,normal),-1.0,1.0);
        const double inset=query.Inset();
        const double distance=clearance*(1.0-alignment)/projectedSize+inset;
        return query.SupportOnPlane(center, center + across * distance, normal, SameFaceDot, query.Skin, outHit);
    }

    bool NearSupport(const FSurfaceQuery& query,const FVector& center,
        const FVector& normal,const FVector& tangent,FHitResult& outHit)
    {
        const double clearance = query.Clearance;
        const FVector heading=UnitTangent(tangent,normal);
        if (heading.IsNearlyZero()==true) return false;

        const double inset=query.Inset();
        if (query.SupportOnPlane(center, center + heading * (clearance + inset), normal, SameFaceDot, query.Skin, outHit)==true)
        {
            return true;
        }

        const FVector surfaceCenter=center-normal*clearance;
        const FVector sideStart=surfaceCenter-normal*inset;
        const double span=(clearance+inset)/MinOuterCrossingDot;
        FHitResult sideHit;
        if (query.Trace(sideStart,sideStart+heading*span,sideHit)==false) return false;
        const FVector sideNormal=sideHit.ImpactNormal.GetSafeNormal();
        const double alignment=FVector::DotProduct(normal,sideNormal);
        const FVector projected=FVector::VectorPlaneProject(sideNormal,normal);
        const double projectedSize=projected.Size();
        if (FMath::Abs(alignment)>=CornerFaceDot || projectedSize<=0.10) return false;
        const FVector across=-projected/projectedSize;
        if (FVector::DotProduct(across,heading)<=MinOuterCrossingDot) return false;

        const double edgeDistance=FVector::DotProduct(surfaceCenter-sideHit.ImpactPoint,sideNormal)/projectedSize;
        const double maxEdgeDistance=clearance*(1.0-alignment)/projectedSize+ query.Skin;
        if (edgeDistance<-SurfaceTolerance || edgeDistance>maxEdgeDistance) return false;
        return query.SupportOnPlane(center, center + across * (FMath::Max(0.0, edgeDistance) + inset), normal, SameFaceDot, query.Skin, outHit);
    }

    template<typename Predicate>
    bool ForSurfaceSamples(const FSurfaceQuery& query, const FVector& start, const FVector& heading,
        double distance, int32 minSamples, bool bIncludeStart, Predicate&& predicate)
    {
        const int32 samples = FMath::Clamp(FMath::CeilToInt(FMath::Abs(distance) / FMath::Max(query.Inset(), query.Skin)),
            minSamples, MaxProbeSamples);
        for (int32 index = bIncludeStart == true ? 0 : 1; index <= samples; ++index)
        {
            const FVector point = start + heading * (distance * static_cast<double>(index) / samples);
            if (predicate(point, distance / samples) == false) return false;
        }
        return true;
    }

    bool HasDirectSupportLine(const FSurfaceQuery& query, const FVector& start, const FVector& heading,
        const FVector& normal, double distance, double minDot, double gapTolerance, bool bIncludeStart = true)
    {
        FHitResult hit;
        return ForSurfaceSamples(query, start, heading, distance, 1, bIncludeStart,
            [&](const FVector& point, double)
            {
                return query.SupportOnPlane(point, point, normal, minDot, gapTolerance, hit);
            });
    }

    bool ConfirmOuterApproach(const FSurfaceQuery& query,const FVector& position,
        const FVector& normal,const FVector& heading,const FVector& nextNormal,
        double cornerDistance)
    {
        const double crossing=FVector::DotProduct(heading,nextNormal);
        if (crossing<=MinOuterCrossingDot) return false;
        const double alignment = FMath::Clamp(FVector::DotProduct(normal, nextNormal), -1.0, 1.0);
        const double boundaryDistance = cornerDistance - query.Clearance * (1.0 - alignment) / crossing;
        const double edgeInset=query.Skin/crossing;
        const double supportedDistance=boundaryDistance-edgeInset;
        if (supportedDistance <= 0.0)
        {
            FHitResult hit;
            return query.SupportOnPlane(position, position, normal, StableSupportDot, query.Skin * 3.0, hit)
                || query.SupportOnPlane(position + heading * supportedDistance, position + heading * supportedDistance,
                    normal, StableSupportDot, query.Skin * 3.0, hit);
        }
        return HasDirectSupportLine(query, position, heading, normal, supportedDistance, StableSupportDot, query.Skin * 3.0);
    }

    bool ReportResult(const TCHAR** outReason, bool bAccepted, const TCHAR* reason)
    {
        if (outReason != nullptr) *outReason = reason;
        return bAccepted;
    }

    bool ConfirmCornerPose(const FSurfaceQuery& query,const FVector& center,
        const FVector& up,const FVector& heading,const FHitResult& face,
        double cornerDistance,const TCHAR** outReason=nullptr)
    {
        const FVector newNormal=face.ImpactNormal.GetSafeNormal();
        const FVector newHeading=TransportTangent(heading,up,newNormal);
        if (newHeading.IsNearlyZero()==true) return ReportResult(outReason, false,TEXT("CornerTangentInvalid"));
        const FVector corner=center+heading*cornerDistance;
        const FQuat target=FRotationMatrix::MakeFromXZ(newHeading,newNormal).ToQuat();
        if (query.CanOrient(corner,target)==false) return ReportResult(outReason, false,TEXT("CornerOrientationBlocked"));

        FHitResult confirmed;
        const bool bDirect = query.SupportOnPlane(corner, corner + newHeading * query.Skin,
            newNormal, SameFaceDot, query.Skin, confirmed);
        if (bDirect==true) return ReportResult(outReason, true,TEXT("CornerPoseDirect"));
        const bool bOuter=FVector::DotProduct(heading,newNormal)>MinOuterCrossingDot;
        if (bOuter==true)
        {
            if (SupportAcrossOuterEdge(query,corner,up,newNormal,newHeading,confirmed)==true)
                return ReportResult(outReason, true,TEXT("CornerPoseAcrossEdge"));
            return ReportResult(outReason, false,TEXT("CornerAcrossEdgeMissing"));
        }
        if (NearSupport(query,corner,newNormal,newHeading,confirmed)==true)
            return ReportResult(outReason, true,TEXT("CornerPoseNear"));
        return ReportResult(outReason, false,TEXT("CornerSupportMissing"));
    }

    bool ConfirmTravelCorner(const FSurfaceQuery& query, const FVector& position, const FVector& normal,
        const FVector& heading, const FHitResult& face, bool bInner, double distance, const TCHAR** outReason = nullptr)
    {
        if (bInner == false && ConfirmOuterApproach(query, position, normal, heading,
            face.ImpactNormal.GetSafeNormal(), distance) == false)
        {
            return ReportResult(outReason, false, TEXT("OuterSourceMissing"));
        }
        return ConfirmCornerPose(query, position, normal, heading, face, distance, outReason);
    }

    struct FLowStepPlan
    {
        double ApproachDistance=0.0;
        double CrossDistance=0.0;
        double BaseHeight=0.0;
        double TargetHeight=0.0;
    };
    bool FindLowStepPlan(const FSurfaceQuery& query,const FVector& position,
        const FVector& up,const FVector& heading,double lookAhead,FLowStepPlan& outPlan,
        const TCHAR*& outReason)
    {
        const double clearance = query.Clearance;
        const double skin = query.Skin;
        const double minRise = UKMSegmentSurfaceMovementMode::MinStepOverHeight;
        outReason=TEXT("NoLowStep");
        if (FVector::DotProduct(up,FVector::UpVector)<UprightDot || heading.IsNearlyZero()) return false;
        const double maxRise=FMath::Min(static_cast<double>(UKMSegmentSurfaceMovementMode::MaxStepOverHeight), clearance + skin * 3.0);
        if (maxRise<minRise) return false;
        FHitResult floor;
        if (query.Support(position, up, floor, maxRise, StableSupportDot) == false)
        {
            return ReportResult(&outReason, false, TEXT("StepNoBaseFloor"));
        }
        const double baseHeight=floor.ImpactPoint.Z+clearance;
        if (position.Z>baseHeight+maxRise+skin) return false;
        FVector baseCenter=position;
        baseCenter.Z=baseHeight;
        FHitResult face;
        double cornerDistance=0.0;
        bool bFoundFace=false;
        const int32 samples = FMath::Clamp(FMath::CeilToInt(clearance / FMath::Max(query.Inset(), skin)),
            1, MaxProbeSamples);
        for (int32 index = 0; index <= samples; ++index)
        {
            const double height = FMath::Lerp(FMath::Min(minRise * 0.5, clearance), clearance,
                static_cast<double>(index) / samples);
            const FVector from = baseCenter - up * (clearance - FMath::Max(skin, height));
            FHitResult candidate;
            if (query.Trace(from,from+heading*(clearance+lookAhead),candidate)==false) continue;
            const FVector normal=candidate.ImpactNormal.GetSafeNormal();
            const double dot=FVector::DotProduct(up,normal);
            double distance=0.0;
            if (FMath::Abs(dot)<=query.ClimbDot && FVector::DotProduct(heading,normal)<-0.10
                && DistanceToSurfacePlane(baseCenter,heading,candidate.ImpactPoint,normal,clearance,distance)
                && distance>=-clearance && distance<=lookAhead)
            {
                face=candidate;
                cornerDistance=distance;
                bFoundFace=true;
                break;
            }
        }
        if (bFoundFace==false)
        {
            return ReportResult(&outReason, false, TEXT("StepNoFrontFace"));
        }
        const double inset=query.Inset();
        FVector topSample=face.ImpactPoint+heading*inset;
        topSample.Z=floor.ImpactPoint.Z+maxRise+skin;
        FHitResult top;
        if (query.TraceAligned(topSample, topSample - up * (maxRise + skin - minRise * 0.5),
            up, StableSupportDot, top) == false)
        {
            return ReportResult(&outReason, false, TEXT("StepNoAdjacentTop"));
        }

        const double rise=top.ImpactPoint.Z-floor.ImpactPoint.Z;
        if (rise<minRise || rise>maxRise)
        {
            return ReportResult(&outReason, false, TEXT("StepHeightOutsideRange"));
        }
        FVector secondSample=topSample+heading*FMath::Min(clearance, query.Inset() * 1.5);
        FHitResult secondTop;
        if (query.TraceAligned(secondSample, secondSample - up * (maxRise + skin - minRise * 0.5),
            up, StableSupportDot, secondTop) == false
            || FMath::Abs(secondTop.ImpactPoint.Z-top.ImpactPoint.Z)>skin)
        {
            return ReportResult(&outReason, false, TEXT("StepTopTooNarrow"));
        }

        const double targetHeight=top.ImpactPoint.Z+clearance;
        if (position.Z>targetHeight+skin)
        {
            return ReportResult(&outReason, false, TEXT("StepAboveTop"));
        }
        const double approach=FMath::Max(0.0,cornerDistance);
        const double cross=FVector::DotProduct(top.ImpactPoint-position,heading);
        if (cross<=SurfaceTolerance || cross<approach) return false;

        FVector liftStart=position+heading*approach;
        liftStart.Z=FMath::Max(position.Z,baseHeight);
        FVector liftEnd=liftStart;liftEnd.Z=targetHeight;
        FVector crossEnd=position+heading*cross;crossEnd.Z=targetHeight;
        const FQuat orientation=FRotationMatrix::MakeFromXZ(heading,up).ToQuat();
        FHitResult blocked;
        if (query.CanOrient(liftEnd,orientation)==false
            || query.CanOrient(crossEnd,orientation)==false
            || ((liftEnd-liftStart).Size()>SurfaceTolerance
                && query.SweepBlocked(liftStart,liftEnd,orientation,blocked))
            || ((crossEnd-liftEnd).Size()>SurfaceTolerance
                && query.SweepBlocked(liftEnd,crossEnd,orientation,blocked)))
        {
            return ReportResult(&outReason, false, TEXT("StepRouteBlocked"));
        }

        outPlan.ApproachDistance=approach;
        outPlan.CrossDistance=cross;
        outPlan.BaseHeight=baseHeight;
        outPlan.TargetHeight=targetHeight;
        outReason=TEXT("StepOverAccepted");
#if ENABLE_DRAW_DEBUG
        if (query.bDrawDebug)
        {
            DrawDebugLine(query.World,liftStart,liftEnd,FColor::Magenta,false,0.f,0,4.f);
            DrawDebugLine(query.World,liftEnd,crossEnd,FColor::Magenta,false,0.f,0,4.f);
        }
#endif
        return true;
    }

    bool FindWalkingFootprintSupport(const FSurfaceQuery& query, const FVector& position,
        const FVector& up, const FVector& heading, FHitResult& outHit)
    {
        const double radius = query.FootprintRadius;
        if (radius <= UE_SMALL_NUMBER || FVector::DotProduct(up, FVector::UpVector) < SameFaceDot)
        {
            return false;
        }
        const FVector forward = UnitTangent(heading, up);
        if (forward.IsNearlyZero() == true)
        {
            return false;
        }
        const FVector side = FVector::CrossProduct(up, forward).GetSafeNormal();
        const FVector directions[] = { -forward, side, -side,
            (-forward + side).GetSafeNormal(), (-forward - side).GetSafeNormal(),
            forward, (forward + side).GetSafeNormal(), (forward - side).GetSafeNormal() };
        constexpr int32 rings = 3;
        const double ringSpacing = FMath::Max(query.Skin, (radius - query.Skin) / rings);
        const double tolerance = FMath::Max(query.Skin * 3.0, ringSpacing);
        for (int32 ring = 1; ring <= rings; ++ring)
        {
            bool bFound = false;
            double bestGap = TNumericLimits<double>::Max();
            for (const FVector& direction : directions)
            {
                FHitResult hit;
                const FVector sample = position + direction * FMath::Min(radius, ringSpacing * ring);
                if (query.Support(sample, up, hit, 0.0, 0.85) == false)
                {
                    continue;
                }
                const double gap = FMath::Abs(query.Gap(position, hit, up));
                if (gap <= tolerance && gap < bestGap)
                {
                    outHit = hit;
                    bestGap = gap;
                    bFound = true;
                }
            }
            if (bFound == true)
            {
                return true;
            }
        }
        return false;
    }

    bool FindCurrentSupport(const FSurfaceQuery& query, const FVector& position,
        const FVector& normal, const FVector& heading, FHitResult& hit, bool bAllowNear = true, double minDot = MinFaceDot, bool bAllowFootprint = true)
    {
        bool bSupported = query.Support(position, normal, hit, 0.0, minDot);
        if (bAllowNear == true && bSupported == false)
        {
            bSupported = NearSupport(query, position, normal, heading, hit);
        }
        if (bAllowFootprint == true && (bSupported == false || FMath::Abs(query.Gap(position, hit, normal)) > query.Skin * 3.0))
        {
            FHitResult footprint;
            if (FindWalkingFootprintSupport(query, position, normal, heading, footprint) == true)
            {
                hit = footprint;
                bSupported = true;
            }
        }
        return bSupported;
    }

    bool ResolveCornerGeometry(const FSurfaceQuery& query, const FVector& position, const FVector& normal,
        const FVector& heading, const FHitResult& hit, bool bInner, double maxAlignment, double maxDistance,
        double& distance)
    {
        const FVector next = hit.ImpactNormal.GetSafeNormal();
        const double alignment = FVector::DotProduct(normal, next);
        const double crossing = FVector::DotProduct(heading, next);
        return alignment >= query.MinTurnDot && alignment < maxAlignment
            && (bInner == true ? crossing < -0.10 : crossing > MinOuterCrossingDot)
            && DistanceToSurfacePlane(position, heading, hit.ImpactPoint, next, query.Clearance, distance)
            && distance >= (bInner == true ? -query.Clearance : -SurfaceTolerance * 4.0)
            && distance <= maxDistance;
    }

    bool ProbeCornerFace(const FSurfaceQuery& query, const FVector& position, const FVector& normal,
        const FVector& heading, double span, bool bInner, double maxAlignment, double maxDistance,
        FHitResult& hit, double& distance, const TCHAR** outReason = nullptr)
    {
        const FVector from = bInner == true ? position
            : position + heading * span - normal * (query.Clearance + query.Inset());
        const FVector to = bInner == true ? position + heading * span : from - heading * (2.0 * span);
        if (query.Trace(from, to, hit) == false)
        {
            return ReportResult(outReason, false, query.LastProbeReason);
        }
        return ReportResult(outReason, ResolveCornerGeometry(query, position, normal, heading, hit,
            bInner, maxAlignment, maxDistance, distance), TEXT("CornerGeometryRejected"));
    }

    bool FindWalkingEntry(const FSurfaceQuery& query,const FVector& position,
        const FVector& up,const FVector& heading,double lookAhead,const TCHAR*& outReason)
    {
        const double clearance = query.Clearance;
        const double reach = query.Reach;
        const double skin = query.Skin;
        outReason=TEXT("HeadingOrUpInvalid");
        if (heading.IsNearlyZero() || FVector::DotProduct(up,FVector::UpVector)<SameFaceDot) return false;
        FHitResult floor;
        if (FindCurrentSupport(query, position, up, heading, floor, false, 0.85) == false)
        {
            return ReportResult(&outReason, false, TEXT("WalkingSupportMissing"));
        }
        const double distance=FVector::DotProduct(position-floor.ImpactPoint,up);
        const double correction=clearance-distance;
        if (FMath::Abs(correction)>reach) {outReason=TEXT("FloorCorrectionTooFar");return false;}
        const FVector center=position+up*correction;

        FHitResult face;
        double cornerDistance=0.0;
        outReason = TEXT("NoClimbFrontHit");
        if (ProbeCornerFace(query, center, up, heading, clearance + lookAhead, true,
            query.ClimbDot + UE_SMALL_NUMBER, lookAhead, face, cornerDistance, &outReason)
            && ConfirmCornerPose(query, center, up, heading, face, cornerDistance, &outReason))
        {
            outReason = TEXT("WallAccepted");
            return true;
        }
        FHitResult aheadFloor;
        const bool bFlatAhead = query.SupportOnPlane(center, center + heading * lookAhead, up, StableSupportDot, skin * 3.0, aheadFloor);
        if (bFlatAhead) return false;

        const double span = clearance + reach + lookAhead;
        FHitResult outer;
        const bool bAccepted = ProbeCornerFace(query, center, up, heading, span, false,
            query.ClimbDot + UE_SMALL_NUMBER, lookAhead + clearance, outer, cornerDistance)
            && ConfirmCornerPose(query, center, up, heading, outer, cornerDistance);
        outReason=bAccepted?TEXT("OuterCornerAccepted"):TEXT("OuterCornerRejected");
        return bAccepted;
    }

    bool HasStableWalkingFloor(const FSurfaceQuery& query,const FVector& position,
        const FVector& normal,const FVector& heading,double clearDistance)
    {
        if (FVector::DotProduct(normal,FVector::UpVector)<UprightDot || heading.IsNearlyZero()) return false;
        const FVector forward=UnitTangent(heading,FVector::UpVector);
        if (forward.IsNearlyZero()) return false;
        const double distance=FMath::Max(clearDistance,query.Clearance);
        FHitResult hit;
        if (query.Trace(position,position+forward*(query.Clearance+distance),hit)) return false;
        return HasDirectSupportLine(query, position, forward, FVector::UpVector, distance, SameFaceDot, query.Skin * 3.0);
    }

    EKMSegmentSurfaceRouteStatus EvaluateTravelRoute(const FSurfaceQuery& query,
        const FVector& position, const FQuat& rotation,
        const FVector& heading, double distance)
    {
        const double clearance = query.Clearance;
        const double reach = query.Reach;
        const double skin = query.Skin;
        const FVector normal = rotation.GetAxisZ();
        const FVector tangent = UnitTangent(heading, normal);
        if (tangent.IsNearlyZero() == true)
        {
            return EKMSegmentSurfaceRouteStatus::Unknown;
        }

        const FQuat targetRotation = FRotationMatrix::MakeFromXZ(tangent, normal).ToQuat();
        FHitResult currentSupport;
        const bool bHasSupport = FindCurrentSupport(query, position, normal, tangent, currentSupport, true, MinFaceDot, false);
        const bool bCoherentSupport = bHasSupport == true
            && FMath::Abs(query.Gap(position, currentSupport, normal)) <= skin * 3.0;
        const bool bCanRotate = FVector::DotProduct(rotation.GetAxisX(), tangent) > 0.99999
            || query.CanOrient(position, targetRotation) == true;
        if (bCoherentSupport == true && bCanRotate == true)
        {
            FHitResult blockingHit;
            const bool bSweepClear = query.SweepBlocked(position, position + tangent * distance,
                targetRotation, blockingHit) == false;
            if (bSweepClear == true)
            {
                double previousGap = query.Gap(position, currentSupport, normal);
                const bool bContinuous = ForSurfaceSamples(query, position, tangent, distance, 2, false,
                    [&](const FVector& sample, double spacing)
                    {
                        FHitResult support;
                        if (FindCurrentSupport(query, sample, normal, tangent, support, true, MinFaceDot, false) == false
                            || FVector::DotProduct(support.ImpactNormal, normal) < StableSupportDot)
                        {
                            return false;
                        }
                        const double gap = query.Gap(sample, support, normal);
                        if (FMath::Abs(gap - previousGap) > FMath::Max(skin * 3.0, spacing * 0.25)
                            || FMath::Abs(gap) > reach)
                        {
                            return false;
                        }
                        previousGap = gap;
                        return true;
                    });
                if (bContinuous == true)
                {
                    return EKMSegmentSurfaceRouteStatus::Clear;
                }
            }
        }

        if (FVector::DotProduct(normal, FVector::UpVector) > UprightDot)
        {
            FLowStepPlan plan;
            const TCHAR* reason = TEXT("NoStep");
            if (FindLowStepPlan(query, position, normal, tangent, distance, plan, reason) == true)
            {
                return EKMSegmentSurfaceRouteStatus::Step;
            }
        }

        if (bCanRotate == false)
        {
            return EKMSegmentSurfaceRouteStatus::Blocked;
        }

        const auto ConfirmRouteCorner = [&](bool bInner)
        {
            FHitResult candidate;
            double cornerDistance = 0.0;
            if (ProbeCornerFace(query, position, normal, tangent, clearance + reach + distance, bInner,
                CornerFaceDot, distance + SurfaceTolerance, candidate, cornerDistance) == false)
            {
                return false;
            }
            if (bInner == true && bCoherentSupport == false)
            {
                return false;
            }
            if (ConfirmTravelCorner(query, position, normal, tangent, candidate, bInner, cornerDistance) == false)
            {
                return false;
            }

            const FVector corner = position + tangent * cornerDistance;
            FHitResult hit;
            if (FMath::Abs(cornerDistance) > SurfaceTolerance
                && query.SweepBlocked(position, corner, targetRotation, hit) == true)
            {
                return false;
            }

            return bInner == false || cornerDistance <= clearance + query.Inset()
                || HasDirectSupportLine(query, position, tangent, normal, cornerDistance - clearance,
                    StableSupportDot, TNumericLimits<double>::Max(), false);
        };

        if (ConfirmRouteCorner(true) == true || ConfirmRouteCorner(false) == true)
        {
            return EKMSegmentSurfaceRouteStatus::Corner;
        }

        return bCoherentSupport == true ? EKMSegmentSurfaceRouteStatus::Blocked
            : EKMSegmentSurfaceRouteStatus::Unknown;
    }

    bool FindSurfaceEscape(const FSurfaceQuery& query, const FVector& normal, const FVector& heading,
        const FHitResult& blockingHit, FVector& outGoal)
    {
        const FVector position = query.Primitive.GetComponentLocation();
        const FQuat rotation = query.Primitive.GetComponentQuat();
        const double minimum = UKMSegmentSurfaceMovementMode::MaxSubstepDistance + query.Skin;
        const double reach = FMath::Max(minimum, query.Clearance);
        const FVector tangent = UnitTangent(FVector::UpVector, normal).GetSafeNormal(UE_SMALL_NUMBER, heading);
        double bestScore = -1.0;

        const auto Consider = [&](const FVector& value)
        {
            const FVector direction = value.GetSafeNormal();
            const double outward = FVector::DotProduct(direction, normal);
            if (outward <= UE_KINDA_SMALL_NUMBER)
            {
                return;
            }
            double distance = reach;
            FHitResult hit;
            if (query.SweepBlocked(position, position + direction * distance, rotation, hit) == true)
            {
                if (hit.bStartPenetrating == true)
                {
                    return;
                }
                distance = FMath::Min(distance, static_cast<double>(hit.Distance) - query.Skin);
            }
            const double separation = distance * outward;
            if (separation < minimum)
            {
                return;
            }
            const FVector goal = position + direction * distance;
            const FVector facing = UnitTangent(direction, FVector::UpVector).GetSafeNormal(UE_SMALL_NUMBER,
                UnitTangent(heading, FVector::UpVector).GetSafeNormal(UE_SMALL_NUMBER, FVector::ForwardVector));
            const FQuat upright = FRotationMatrix::MakeFromXZ(facing, FVector::UpVector).ToQuat();
            const bool bUprightClear = query.CanOrient(goal, upright);
            const double score = separation + (bUprightClear == true ? reach : 0.0);
            if (score > bestScore)
            {
                bestScore = score;
                outGoal = goal;
            }
        };

        Consider(normal);
        Consider(normal + blockingHit.ImpactNormal);
        constexpr int32 samples = 8;
        for (int32 index = 0; index < samples; ++index)
        {
            Consider(normal + FQuat(normal, 2.0 * UE_PI * index / samples).RotateVector(tangent));
        }
        return bestScore >= 0.0;
    }

    struct FSurfaceMotion
    {
        const FSurfaceQuery& Query;
        const FSimulationTickParams& Params;
        UPrimitiveComponent* Updated;
        const double DeltaTime;
        const bool bLog;
        FMovementRecord Record;
        FVector Normal;
        FVector IntentHeading;
        FVector Heading;
        double TravelSpeed = 0.0;
        double Remaining = 0.0;
        double MovedDistance = 0.0;
        double LiftedDistance = 0.0;
        bool bIsDetached = false;
        bool bIsBlocked = false;
        bool bIsSupported = false;
        const TCHAR* AdvanceReason = TEXT("Advance");
        const TCHAR* CornerReason = TEXT("None");
        FVector CornerNormal = FVector::ZeroVector;
        double CornerDistance = 0.0;
        FHitResult BlockingHit;
        FVector EscapeVelocity = FVector::ZeroVector;
        FVector EscapeHeading = FVector::ZeroVector;
        bool bIsEscaping = false;

        FSurfaceMotion(const FSurfaceQuery& query, const FSimulationTickParams& params, double deltaTime, bool bLogging)
            : Query(query), Params(params), Updated(&query.UpdatedPrimitive), DeltaTime(deltaTime), bLog(bLogging)
        {
            Record.SetDeltaSeconds(static_cast<float>(DeltaTime));
            Normal = Updated->GetUpVector();
            IntentHeading = Params.ProposedMove.bHasDirIntent == true
                ? UnitTangent(Params.ProposedMove.DirectionIntent, Normal) : FVector::ZeroVector;
            Heading = HasHeadingIntent() == true ? IntentHeading : UnitTangent(Params.ProposedMove.LinearVelocity, Normal);
            if (Heading.IsNearlyZero() == true)
            {
                Heading = UnitTangent(Updated->GetForwardVector(), Normal);
            }
            TravelSpeed = FVector::VectorPlaneProject(Params.ProposedMove.LinearVelocity, Normal).Size();
            Remaining = TravelSpeed * DeltaTime;
        }

        bool HasHeadingIntent() const { return IntentHeading.IsNearlyZero() == false; }
        bool IsRotateOnly() const { return HasHeadingIntent() == true && TravelSpeed * DeltaTime <= SurfaceTolerance; }

        bool Move(const FVector& delta, const FQuat& rotation)
        {
            FHitResult hit;
            const FVector before = Updated->GetComponentLocation();
            UMovementUtils::TrySafeMoveAndSlideUpdatedComponent(Params.MovingComps, delta, rotation, true,
                hit, ETeleportType::None, Record, false);
            if (hit.bBlockingHit == true || hit.bStartPenetrating == true)
            {
                BlockingHit = hit;
            }
            return hit.bStartPenetrating == false && hit.bBlockingHit == false
                && (Updated->GetComponentLocation() - before - delta).Size() <= SurfaceTolerance * 4.0;
        }

        bool RotateTo(const FVector& newNormal, const FVector& newHeading)
        {
            if (newHeading.IsNearlyZero() == true) return false;
            const FQuat current = Updated->GetComponentQuat();
            if (FVector::DotProduct(current.GetAxisZ(), newNormal) <= 0.99999
                || FVector::DotProduct(current.GetAxisX(), newHeading) <= 0.99999)
            {
                const FQuat target = FRotationMatrix::MakeFromXZ(newHeading, newNormal).ToQuat();
                if (Query.CanOrient(Updated->GetComponentLocation(), target) == false
                    || Move(FVector::ZeroVector, target) == false
                    || FVector::DotProduct(Updated->GetUpVector(), newNormal) <= UprightDot)
                {
                    return false;
                }
            }
            Normal = newNormal;
            Heading = newHeading;
            return true;
        }

        bool AdvanceEscape(const FVector& goal)
        {
            bIsEscaping = true;
            AdvanceReason = TEXT("SurfaceEscape");
            const FVector before = Updated->GetComponentLocation();
            const FVector delta = goal - before;
            const FVector step = delta.GetClampedToMaxSize(Query.CorrectionSpeed * DeltaTime);
            const bool bMoved = step.IsNearlyZero() == true || Move(step, Updated->GetComponentQuat()) == true;
            const FVector displacement = Updated->GetComponentLocation() - before;
            EscapeVelocity = displacement / DeltaTime;
            MovedDistance = displacement.Size();
            if (FVector::DistSquared(Updated->GetComponentLocation(), goal) <= FMath::Square(SurfaceTolerance * 4.0))
            {
                EscapeHeading = UnitTangent(delta, FVector::UpVector).GetSafeNormal(UE_SMALL_NUMBER,
                    UnitTangent(Heading, FVector::UpVector).GetSafeNormal(UE_SMALL_NUMBER, FVector::ForwardVector));
                RotateTo(FVector::UpVector, EscapeHeading);
                bIsDetached = true;
                AdvanceReason = TEXT("SurfaceEscapeReleased");
                return true;
            }
            if (bMoved == false)
            {
                bIsBlocked = true;
                AdvanceReason = TEXT("SurfaceEscapeBlocked");
                return false;
            }
            return true;
        }

        void OrientForInput()
        {
            if (bIsBlocked == false && bIsDetached == false && (Remaining > SurfaceTolerance || HasHeadingIntent() == true)
                && RotateTo(Normal, Heading) == false)
            {
                AdvanceReason = TEXT("OrientationBlocked");
                bIsBlocked = true;
            }
        }

        bool MoveAlong(const FVector& direction, double distance, double& outTravel)
        {
            if (distance <= SurfaceTolerance) return true;
            const FVector before = Updated->GetComponentLocation();
            const bool bMoved = Move(direction * distance, Updated->GetComponentQuat());
            const double progressed = FMath::Clamp(FVector::DotProduct(Updated->GetComponentLocation() - before,
                direction), 0.0, distance);
            Remaining = FMath::Max(0.0, Remaining - progressed);
            outTravel += progressed;
            return bMoved == true && progressed >= distance - SurfaceTolerance * 4.0;
        }

        bool Step(double distance)
        {
            return MoveAlong(Heading, distance, MovedDistance);
        }

        bool ApplyContactCorrection(double correction, double limit)
        {
            return FMath::Abs(correction) <= SurfaceTolerance
                || Move(Normal * FMath::Clamp(correction, -limit, limit), Updated->GetComponentQuat());
        }

        bool CorrectLocalContact(double limit)
        {
            FHitResult contact;
            double correction = 0.0;
            if (Query.FindLocalContact(Updated->GetComponentLocation(), Normal,
                Updated->GetComponentQuat(), contact, correction) == false)
            {
                return false;
            }

            return ApplyContactCorrection(correction, limit) == true
                || Query.FindLocalContact(Updated->GetComponentLocation(), Normal,
                    Updated->GetComponentQuat(), contact, correction);
        }

        bool CorrectContact(const FHitResult& hit, double limit, bool bCheckReach)
        {
            const double correction = -Query.Gap(Updated->GetComponentLocation(), hit, Normal);
            if (FMath::Abs(correction) > Query.Skin * 3.0 && CorrectLocalContact(limit) == true)
            {
                return true;
            }
            if (bCheckReach == true && FMath::Abs(correction) > Query.Reach)
            {
                return true;
            }
            return ApplyContactCorrection(correction, limit) == true || CorrectLocalContact(limit);
        }

        bool AdvanceLocalContact(double slice)
        {
            FHitResult contact;
            double correction = 0.0;
            const FVector next = Updated->GetComponentLocation() + Heading * slice;
            if (bIsSupported == false && Query.FindLocalContact(next, Normal,
                Updated->GetComponentQuat(), contact, correction) == false)
            {
                bIsDetached = true;
                AdvanceReason = TEXT("NoCurrentSupport");
                return false;
            }

            if (Step(slice) == false)
            {
                bIsBlocked = true;
                AdvanceReason = TEXT("LocalStepBlocked");
                return false;
            }

            const double limit = Query.CorrectionSpeed * slice / FMath::Max(1.0, TravelSpeed);
            if (CorrectLocalContact(limit) == true)
            {
                bIsSupported = true;
                AdvanceReason = TEXT("ShapeSupport");
                return true;
            }

            const FVector position = Updated->GetComponentLocation();
            bIsSupported = FindCurrentSupport(Query, position, Normal, Heading, contact)
                && FMath::Abs(Query.Gap(position, contact, Normal)) <= Query.Skin * 3.0;
            if (bIsSupported == true)
            {
                AdvanceReason = TEXT("LocalSupport");
                return true;
            }
            bIsDetached = true;
            AdvanceReason = TEXT("SurfaceEdgeReleased");
            return false;
        }

        void AdvanceLowStep(const FLowStepPlan& lowStep)
        {
            bIsSupported=true;
            const double baseCorrection=lowStep.BaseHeight-Updated->GetComponentLocation().Z;
            if (baseCorrection>SurfaceTolerance)
            {
                const double limit=Query.CorrectionSpeed * DeltaTime;
                if (Move(Normal*FMath::Min(limit,baseCorrection),Updated->GetComponentQuat())==false)
                    bIsBlocked=true;
            }
            OrientForInput();
            if (Remaining > SurfaceTolerance && bIsBlocked == false)
            {
                const double approach=FMath::Min(Remaining,lowStep.ApproachDistance);
                if (Step(approach)==false) bIsBlocked=true;
                if (bIsBlocked==false && Remaining>SurfaceTolerance && approach>=lowStep.ApproachDistance-SurfaceTolerance)
                {
                    const double rise=FMath::Max(0.0,lowStep.TargetHeight-Updated->GetComponentLocation().Z);
                    const double lift=FMath::Min(Remaining,rise);
                    bIsBlocked = MoveAlong(Normal, lift, LiftedDistance) == false;
                    if (bIsBlocked==false && Remaining>SurfaceTolerance
                        && Updated->GetComponentLocation().Z>=lowStep.TargetHeight-SurfaceTolerance)
                    {
                        const double cross=FMath::Max(0.0,lowStep.CrossDistance-approach);
                        if (Step(FMath::Min(Remaining,cross))==false) bIsBlocked=true;
                    }
                }
            }
            Remaining=0.0;
        }

        bool CommitCorner(const FHitResult& candidate, bool bInner, double cornerDistance, double slice)
        {
            if (bInner && cornerDistance<-SurfaceTolerance)
            {
                if (Move(Heading*cornerDistance,Updated->GetComponentQuat())==false)
                {
                    AdvanceReason = TEXT("CornerApproachBlocked");
                    return false;
                }
            }
            const double distance=FMath::Clamp(cornerDistance,0.0,slice);
            if (Step(distance)==false)
            {
                AdvanceReason = TEXT("CornerApproachBlocked");
                return false;
            }
            const FVector newNormal=candidate.ImpactNormal.GetSafeNormal();
            const FVector newHeading=TransportTangent(Heading,Normal,newNormal);
            const FVector center=Updated->GetComponentLocation();
            CornerNormal=newNormal;
            CornerDistance=cornerDistance;
            if (ConfirmCornerPose(Query,center,Normal,Heading,candidate,0.0,&CornerReason)==false)
            {
                AdvanceReason=TEXT("CornerCommitRejected");
                return false;
            }
            const FVector previousNormal = Normal;
            if (RotateTo(newNormal,newHeading)==false)
            {
                CornerReason=TEXT("CornerRotationRejected");
                AdvanceReason=TEXT("CornerCommitRejected");
                return false;
            }
            if (bLog==true)
            {
                UE_LOG(LogTemp,Log,TEXT("[SegmentCorner] Commit Inner=%d Root=%s From=%s To=%s Heading=%s Proof=%s"),
                    static_cast<int32>(bInner),*center.ToCompactString(),*previousNormal.ToCompactString(),
                    *newNormal.ToCompactString(),*newHeading.ToCompactString(),CornerReason);
            }
            bIsSupported=true;
            return true;
        }

        bool AdvanceFaceSlice(double slice)
        {
            const double clearance = Query.Clearance;
            const double reach = Query.Reach;
            FHitResult support;
            const FVector position=Updated->GetComponentLocation();
            bIsSupported = FindCurrentSupport(Query, position, Normal, Heading, support);
            if (bIsSupported == false)
            {
                double correction = 0.0;
                bIsSupported = Query.FindLocalContact(position, Normal, Updated->GetComponentQuat(), support, correction);
            }
            FHitResult nextSupport;
            FHitResult candidate;
            double cornerDistance = 0.0;
            const double span = clearance + reach + slice;
            bool bInner = ProbeCornerFace(Query, position, Normal, Heading, span, true, CornerFaceDot,
                TNumericLimits<double>::Max(), candidate, cornerDistance);
            bool bCandidate = bInner;

            const bool bNextSupport = Query.Support(position + Heading * slice, Normal, nextSupport);
            if (bNextSupport == true && FVector::DotProduct(Normal, nextSupport.ImpactNormal) < SameFaceDot)
            {
                const bool bSupportInner = FVector::DotProduct(Heading, nextSupport.ImpactNormal) < 0.0;
                double distance = 0.0;
                if (ResolveCornerGeometry(Query, position, Normal, Heading, nextSupport, bSupportInner,
                    SameFaceDot, slice + SurfaceTolerance, distance) == true
                    && (bCandidate == false || distance < cornerDistance)
                    && ConfirmTravelCorner(Query, position, Normal, Heading, nextSupport, bSupportInner, distance, &CornerReason) == true)
                {
                    bInner = bSupportInner;
                    bCandidate = true;
                    candidate = nextSupport;
                    cornerDistance = distance;
                }
            }
            FHitResult bridgeSupport;
            const bool bBridgeSupport=bNextSupport==false && NearSupport(Query,position+Heading*slice,Normal,Heading,bridgeSupport);
            if (bCandidate==false && ((bNextSupport==false && bBridgeSupport==false) || bIsSupported==false))
            {
                FHitResult outerHit;
                double distance = 0.0;
                if (ProbeCornerFace(Query, position, Normal, Heading, span, false, CornerFaceDot, span,
                    outerHit, distance, &CornerReason) == true)
                {
                    const FVector face = outerHit.ImpactNormal.GetSafeNormal();
                    CornerNormal = face;
                    CornerDistance = distance;
                    if (ConfirmTravelCorner(Query, position, Normal, Heading, outerHit, false, distance, &CornerReason) == true)
                    {
                        cornerDistance = distance;
                        bCandidate = true;
                        candidate = outerHit;
                    }
                }
            }

            if (bCandidate && cornerDistance<=slice+SurfaceTolerance)
            {
                bIsBlocked = CommitCorner(candidate, bInner, cornerDistance, slice) == false;
                return bIsBlocked == false;
            }
            if (bNextSupport==false && bBridgeSupport==false && (bCandidate==false || bInner==true))
            {
                const bool bShortFloorHandoff = bCandidate == true && bInner == true
                    && FMath::Abs(Normal.Z) < 0.2 && Heading.Z < -0.8
                    && candidate.ImpactNormal.Z > SameFaceDot
                    && cornerDistance >= 0.0 && cornerDistance <= clearance * 0.5;
                const bool bSupportedApproach = bIsSupported == true && bCandidate == true
                    && cornerDistance >= slice && cornerDistance <= span;
                bool bVerifiedApproach = false;
                if ((bShortFloorHandoff == true || bSupportedApproach == true)
                    && ConfirmCornerPose(Query, position, Normal, Heading, candidate, cornerDistance) == true)
                {
                    FHitResult blocked;
                    bVerifiedApproach = bShortFloorHandoff == true || Query.SweepBlocked(position,
                        position + Heading * slice, Updated->GetComponentQuat(), blocked) == false;
                }
                if (bVerifiedApproach == false)
                {
                    if (bCandidate == false)
                    {
                        return AdvanceLocalContact(slice);
                    }
                    bIsDetached = bIsSupported == false;
                    bIsBlocked = bIsSupported == true;
                    AdvanceReason = bIsDetached == true ? TEXT("NoCurrentSupport")
                        : bCandidate == true ? TEXT("CornerApproachUnconfirmed") : TEXT("NoContinuation");
                    return false;
                }
            }
            if (Step(slice)==false) { AdvanceReason = TEXT("StepBlocked"); bIsBlocked=true;return false; }
            if (bNextSupport)
            {
                const FVector newNormal=nextSupport.ImpactNormal.GetSafeNormal();
                const double dot=FVector::DotProduct(Normal,newNormal);
                if (dot>=SameFaceDot && dot<0.9999)
                {
                    const FVector newHeading=TransportTangent(Heading,Normal,newNormal);
                    RotateTo(newNormal, newHeading);
                }
                const double limit = Query.CorrectionSpeed
                    * slice / FMath::Max(1.0, TravelSpeed);
                if (CorrectContact(nextSupport, limit, true) == false)
                {
                    AdvanceReason = TEXT("ContactCorrectionBlocked");
                    bIsBlocked = true;
                    return false;
                }
            }
            return true;
        }

        void AdvanceFaces()
        {
            FHitResult support;
            bIsSupported = FindCurrentSupport(Query, Updated->GetComponentLocation(), Normal, Heading, support);
            const double correctionLimit = Query.CorrectionSpeed * DeltaTime;
            if (bIsSupported == true)
            {
                CorrectContact(support, correctionLimit, false);
            }
            else
            {
                bIsSupported = CorrectLocalContact(correctionLimit);
            }
            if (Remaining <= SurfaceTolerance)
            {
                bIsDetached = bIsSupported == false;
            }
            OrientForInput();
            for (int32 iteration = 0; iteration < MaxSurfaceIterations && Remaining > SurfaceTolerance
                && bIsDetached == false && bIsBlocked == false; ++iteration)
            {
                if (AdvanceFaceSlice(FMath::Min(Remaining, static_cast<double>(UKMSegmentSurfaceMovementMode::MaxSubstepDistance))) == false)
                {
                    break;
                }
            }
        }
    };

    bool EvaluateWalkingEntry(const FSurfaceQuery& query, const FVector& heading, double lookAhead,
        const TCHAR*& reason)
    {
        const FVector position = query.Primitive.GetComponentLocation();
        const FVector up = query.Primitive.GetUpVector();
        if (FindWalkingEntry(query, position, up, heading, lookAhead, reason) == true)
        {
            return true;
        }
        FHitResult hit;
        if (query.SweepBlocked(position, position + heading * (lookAhead + query.Clearance),
            query.Primitive.GetComponentQuat(), hit) == false)
        {
            return false;
        }
        FLowStepPlan plan;
        const TCHAR* stepReason = TEXT("NoStep");
        if (FindLowStepPlan(query, position, up, heading, lookAhead, plan, stepReason) == true)
        {
            reason = stepReason;
            return true;
        }
        if (FCString::Strncmp(reason, TEXT("Corner"), 6) != 0)
        {
            reason = stepReason;
        }
        return false;
    }

    const UKMSegmentMoverComponent* GetSegmentMover(const USceneComponent& updated)
    {
        const AActor* owner = updated.GetOwner();
        const UKMSegmentMoverComponent* mover = owner != nullptr
            ? owner->FindComponentByClass<UKMSegmentMoverComponent>() : nullptr;
        return mover != nullptr && mover->GetUpdatedComponent() == &updated ? mover : nullptr;
    }
}

EKMSegmentSurfaceRouteStatus UKMSegmentSurfaceMovementMode::ProbeTravelRoute(USceneComponent* updated,
    const FVector& direction, float lookAheadDistance) const
{
    UPrimitiveComponent* primitive = GetQueryPrimitive(updated);
    if (primitive == nullptr)
    {
        return EKMSegmentSurfaceRouteStatus::Unknown;
    }
    const FSurfaceQuery query(*primitive, *this, DrawSurfaceProbeDebug);
    return query.bIsValid == true
        ? EvaluateTravelRoute(query, primitive->GetComponentLocation(), primitive->GetComponentQuat(),
            direction, FMath::Max(static_cast<double>(MaxSubstepDistance), static_cast<double>(lookAheadDistance)))
        : EKMSegmentSurfaceRouteStatus::Unknown;
}

bool UKMSegmentSurfaceMovementMode::ProbeWalkingEntry(USceneComponent* updated, const FVector& direction) const
{
    UPrimitiveComponent* primitive = GetQueryPrimitive(updated);
    if (primitive == nullptr)
    {
        return false;
    }
    const FSurfaceQuery query(*primitive, *this, false);
    const FVector heading = UnitTangent(direction, primitive->GetUpVector());
    const TCHAR* reason = TEXT("NoSurface");
    return query.bIsValid == true && heading.IsNearlyZero() == false
        && EvaluateWalkingEntry(query, heading, EntryLookAhead, reason);
}

bool UKMSegmentSurfaceMovementMode::CanEnterFromWalking(const FSimulationTickParams& params, const TCHAR** outReason) const
{
    UPrimitiveComponent* primitive = GetQueryPrimitive(params.MovingComps.UpdatedComponent.Get());
    if (primitive == nullptr || primitive != params.MovingComps.UpdatedPrimitive.Get())
    {
        return ReportResult(outReason, false, TEXT("UpdatedPrimitiveOrQueryInvalid"));
    }
    const UKMSegmentMoverComponent* mover = GetSegmentMover(*primitive);
    if (mover != nullptr && mover->IsUsingNavigationRoute() == true)
    {
        return ReportResult(outReason, false, TEXT("NavigationCommitted"));
    }
    const FCharacterDefaultInputs* inputs = params.StartState.InputCmd.InputCollection.FindDataByType<FCharacterDefaultInputs>();
    if (HasMovementInput(inputs) == false)
    {
        return ReportResult(outReason, false, TEXT("NoCharacterInput"));
    }
    const FVector input = inputs->GetMoveInput_WorldSpace();
    if (input.ContainsNaN() == true || input.SizeSquared() <= UE_KINDA_SMALL_NUMBER)
    {
        return ReportResult(outReason, false, TEXT("ZeroOrInvalidInput"));
    }
    const FVector heading = UnitTangent(input, primitive->GetUpVector());
    if (heading.IsNearlyZero() == true || (mover != nullptr && mover->ShouldAllowSurfaceEntryForTarget(heading) == false))
    {
        return ReportResult(outReason, false, TEXT("TurningTowardTarget"));
    }
    const FSurfaceQuery query(*primitive, *this, DrawSurfaceProbeDebug);
    if (query.bIsValid == false)
    {
        return ReportResult(outReason, false, TEXT("UnsupportedCollisionShape"));
    }
    const double dt = GetStepSeconds(params.TimeStep);
    const double speed = FMath::Max(static_cast<double>(MaxMoveSpeed), params.ProposedMove.LinearVelocity.Size());
    const TCHAR* reason = TEXT("NoSurface");
    const bool bResult = EvaluateWalkingEntry(query, heading, GetEntryDistance(speed * dt), reason);
    return ReportResult(outReason, bResult, reason);
}

void UKMSegmentSurfaceMovementMode::GenerateMove_Implementation(const FMoverSimContext& simContext,
    const FMoverTickStartData& startState, const FMoverTimeStep& timeStep,
    FProposedMove& outProposedMove) const
{
    static_cast<void>(simContext);
    outProposedMove=FProposedMove();
    const FMoverDefaultSyncState* state=startState.SyncState.SyncStateCollection.FindDataByType<FMoverDefaultSyncState>();
    const FCharacterDefaultInputs* inputs=startState.InputCmd.InputCollection.FindDataByType<FCharacterDefaultInputs>();
    if (state==nullptr || inputs==nullptr) return;

    const FQuat orientation=state->GetOrientation_WorldSpace().Quaternion();
    const FVector normal=orientation.GetAxisZ();
    const FVector forward=orientation.GetAxisX();
    const FVector input=inputs->GetMoveInput_WorldSpace();
    const double maxSpeed=FMath::Max(1.0,static_cast<double>(MaxMoveSpeed));
    const bool bInputValid = input.ContainsNaN() == false && HasMovementInput(inputs) == true;
    double wantedSpeed = 0.0;
    if (bInputValid == true)
    {
        wantedSpeed = inputs->GetMoveInputType() == EMoveInputType::Velocity
            ? FMath::Min(input.Size(), maxSpeed) : FMath::Clamp(input.Size(), 0.0, 1.0) * maxSpeed;
    }

    FVector heading = bInputValid == true ? UnitTangent(input, normal) : FVector::ZeroVector;
    if (bInputValid == true && wantedSpeed > UE_SMALL_NUMBER && heading.IsNearlyZero() == true
        && (FVector::DotProduct(input, normal) < -UE_SMALL_NUMBER
            || (FMath::Abs(normal.Z) < 0.65 && input.IsNearlyZero() == false)))
    {
        heading = UnitTangent(forward, normal);
    }
    if (heading.IsNearlyZero() == true)
    {
        wantedSpeed = 0.0;
    }

    const bool bHasIntent = wantedSpeed > UE_SMALL_NUMBER;
    const FVector priorVelocity = state->GetVelocity_WorldSpace();
    const FVector old = FVector::VectorPlaneProject(priorVelocity, normal).GetClampedToMaxSize(maxSpeed);
    double oldSpeed = old.Size();

    if (bHasIntent == true
        && FVector::DotProduct(normal, FVector::UpVector) > UprightDot && priorVelocity.Z > 0.0
        && FVector::DotProduct(heading, old) >= 0.0)
    {
        oldSpeed = FMath::Max(oldSpeed, FMath::Min(maxSpeed, priorVelocity.Size()));
    }

    const double dt = GetStepSeconds(timeStep);
    const double rate = FMath::Max(1.0, static_cast<double>(wantedSpeed > oldSpeed ? Acceleration : Deceleration));
    const double speed = FMath::Clamp(wantedSpeed, FMath::Max(0.0, oldSpeed - rate * dt),
        FMath::Min(maxSpeed, oldSpeed + rate * dt));
    const FVector movementHeading = bHasIntent == true ? heading : old.GetSafeNormal();
    outProposedMove.LinearVelocity = movementHeading * speed;
    outProposedMove.AngularVelocityDegrees = FVector::ZeroVector;
    outProposedMove.DirectionIntent = bHasIntent == true ? heading * (wantedSpeed / maxSpeed) : FVector::ZeroVector;
    outProposedMove.bHasDirIntent = bHasIntent;
}

void UKMSegmentSurfaceMovementMode::SimulationTick_Implementation(const FSimulationTickParams& params,
    FMoverTickEndData& outputState)
{
    const FMoverDefaultSyncState* start=params.StartState.SyncState.SyncStateCollection.FindDataByType<FMoverDefaultSyncState>();
    FMoverDefaultSyncState& output=outputState.SyncState.SyncStateCollection.FindOrAddMutableDataByType<FMoverDefaultSyncState>();
    ReleaseHeading = FVector::ZeroVector;
    if (start==nullptr)
    {
        bIsTravelStalled = false;
        bIsEscapingSurface = false;
        BlockedIntentDistance = 0.0;
        return;
    }
    output=*start;
    const double dt = GetStepSeconds(params.TimeStep);
    if (dt<=UE_SMALL_NUMBER) return;
    USceneComponent* updated=params.MovingComps.UpdatedComponent.Get();
    UPrimitiveComponent* primitive=params.MovingComps.UpdatedPrimitive.Get();
    if (IsInGameThread()==false || updated==nullptr || primitive==nullptr
        || updated!=primitive || updated->GetWorld()==nullptr)
    {
        bIsTravelStalled = false;
        bIsEscapingSurface = false;
        BlockedIntentDistance = 0.0;
        WriteSyncState(output, start->GetLocation_WorldSpace(), start->GetOrientation_WorldSpace());
        return;
    }

    const FSurfaceQuery query(*primitive, *this, DrawSurfaceProbeDebug);
    if (query.bIsValid == false || primitive->IsQueryCollisionEnabled() == false)
    {
        bIsTravelStalled = false;
        bIsEscapingSurface = false;
        BlockedIntentDistance = 0.0;
        WriteSyncState(output, updated->GetComponentLocation(), updated->GetComponentRotation());
        return;
    }

    FSurfaceMotion motion(query, params, dt, bEnableLegacySurfaceLogs && bIsLoggingSurfaceTransitions);
    FLowStepPlan lowStep;
    const TCHAR* lowStepReason = TEXT("NoStep");
    const bool bLowStep = bIsEscapingSurface == false
        && FVector::DotProduct(motion.Normal, FVector::UpVector) > UprightDot
        && FindLowStepPlan(query, updated->GetComponentLocation(), motion.Normal, motion.Heading,
            GetEntryDistance(motion.TravelSpeed * dt), lowStep, lowStepReason);
    if (bIsEscapingSurface == true)
    {
        if (motion.HasHeadingIntent() == false)
        {
            bIsEscapingSurface = false;
        }
        else if (motion.AdvanceEscape(EscapeGoal) == false || motion.bIsDetached == true)
        {
            bIsEscapingSurface = false;
            if (motion.bIsDetached == true)
            {
                ReleaseHeading = motion.EscapeHeading;
            }
        }
    }
    else if (bLowStep == true)
    {
        motion.AdvanceLowStep(lowStep);
    }
    else
    {
        motion.AdvanceFaces();
    }

    const FVector position = updated->GetComponentLocation();
    const double progressDistance = MaxSubstepDistance + SurfaceSkin * 2.0;
    if (FVector::DistSquared(position, BlockedAnchor) >= FMath::Square(progressDistance)
        || motion.HasHeadingIntent() == false || motion.bIsEscaping == true || motion.bIsDetached == true)
    {
        BlockedAnchor = position;
        BlockedIntentDistance = 0.0;
    }
    if (motion.bIsEscaping == false && motion.bIsDetached == false && motion.bIsBlocked == true
        && motion.HasHeadingIntent() == true && motion.Normal.Z < MinFaceDot)
    {
        BlockedIntentDistance += FMath::Clamp(params.ProposedMove.DirectionIntent.Size(), 0.0, 1.0)
            * motion.Query.CorrectionSpeed * dt;
        if (BlockedIntentDistance >= query.FootprintRadius)
        {
            BlockedIntentDistance = 0.0;
            bIsEscapingSurface = FindSurfaceEscape(query, motion.Normal, motion.Heading,
                motion.BlockingHit, EscapeGoal);
            if (bIsEscapingSurface == true)
            {
                const UKMSegmentMoverComponent* mover = GetSegmentMover(*updated);
                if (bEnableLegacySurfaceLogs && (bIsLoggingSurfaceTransitions == true || (mover != nullptr && mover->bIsLoggingTargetRoute == true)))
                {
                    UE_LOG(LogTemp, Log, TEXT("[SegmentEscape] Root=%s Goal=%s Up=%s"),
                        *position.ToCompactString(), *EscapeGoal.ToCompactString(), *motion.Normal.ToCompactString());
                }
            }
        }
    }

    const bool bTravelStalled = motion.HasHeadingIntent() == true
        && (motion.bIsBlocked == true || motion.bIsDetached == true)
        && motion.TravelSpeed * dt > SurfaceTolerance
        && motion.MovedDistance + motion.LiftedDistance <= SurfaceTolerance * 4.0;
    const double stallDebugTime = FPlatformTime::Seconds();
    if (bTravelStalled != bIsTravelStalled || (bTravelStalled == true && stallDebugTime >= NextStallDebugTime))
    {
        NextStallDebugTime = stallDebugTime + SurfaceDebugInterval;
        const UKMSegmentMoverComponent* mover = GetSegmentMover(*updated);
        if (bEnableLegacySurfaceLogs && (bIsLoggingSurfaceTransitions == true || (mover != nullptr && mover->bIsLoggingTargetRoute == true)))
        {
            UE_LOG(LogTemp, Log, TEXT("[SegmentStall] Active=%d Reason=%s Corner=%s Probe=%s Root=%s Up=%s Heading=%s Speed=%.1f Travel=%.3f HitActor=%s Hit=%s HitN=%s Pen=%d"),
                static_cast<int32>(bTravelStalled), motion.AdvanceReason, motion.CornerReason, query.LastProbeReason,
                *updated->GetComponentLocation().ToCompactString(), *motion.Normal.ToCompactString(),
                *motion.Heading.ToCompactString(), motion.TravelSpeed, motion.MovedDistance + motion.LiftedDistance,
                *GetNameSafe(motion.BlockingHit.GetActor()), *GetNameSafe(motion.BlockingHit.GetComponent()),
                *motion.BlockingHit.ImpactNormal.ToCompactString(),
                static_cast<int32>(motion.BlockingHit.bStartPenetrating));
        }
    }
    bIsTravelStalled = bTravelStalled;

    if (bEnableLegacySurfaceLogs && bIsLoggingSurfaceTransitions && IsInGameThread())
    {
        const double now=FPlatformTime::Seconds();
        if (now>=NextSurfaceDebugTime)
        {
            NextSurfaceDebugTime=now+SurfaceDebugInterval;
            UE_LOG(LogTemp, Log, TEXT("[SegmentSurface][Sim] Step=%d StepReason=%s Advance=%s Supported=%d Blocked=%d Detach=%d Root=%s Speed=%.1f Travel=%.3f Lift=%.3f Remaining=%.3f Heading=%s Up=%s Corner=%s CornerN=%s CornerD=%.2f Intent=%s Facing=%s RotateOnly=%d"),
                static_cast<int32>(bLowStep), lowStepReason, motion.AdvanceReason, static_cast<int32>(motion.bIsSupported),
                static_cast<int32>(motion.bIsBlocked), static_cast<int32>(motion.bIsDetached),
                *updated->GetComponentLocation().ToString(), motion.TravelSpeed, motion.MovedDistance, motion.LiftedDistance,
                motion.Remaining, *motion.Heading.ToCompactString(),*motion.Normal.ToCompactString(),motion.CornerReason,
                *motion.CornerNormal.ToCompactString(), motion.CornerDistance, *motion.IntentHeading.ToCompactString(),
                *updated->GetForwardVector().ToCompactString(), static_cast<int32>(motion.IsRotateOnly()));
        }
    }
    bool bReturnToWalking=false;
    if (bLowStep==false && motion.bIsEscaping==false && motion.bIsDetached==false && motion.bIsBlocked==false
        && HasStableWalkingFloor(query,updated->GetComponentLocation(),motion.Normal,motion.Heading,
            GetEntryDistance(motion.TravelSpeed * dt)))
    {
        const FVector walkingHeading=UnitTangent(motion.Heading,FVector::UpVector);
        bReturnToWalking=motion.RotateTo(FVector::UpVector,walkingHeading);
    }
    const FVector velocity = motion.bIsEscaping == true ? motion.EscapeVelocity
        : (motion.Heading * motion.MovedDistance + FVector::UpVector * motion.LiftedDistance) / dt;
    const FVector intent = motion.HasHeadingIntent() == true
        ? motion.Heading * FMath::Clamp(params.ProposedMove.DirectionIntent.Size(), 0.0, 1.0) : FVector::ZeroVector;
    WriteSyncState(output, updated->GetComponentLocation(), updated->GetComponentRotation(), velocity, intent);
    if (motion.bIsDetached == true || bReturnToWalking == true)
    {
        bIsEscapingSurface = false;
        BlockedIntentDistance = 0.0;
        outputState.MovementEndState.NextModeName = motion.bIsDetached == true ? UnsupportedMovementMode : WalkingMovementMode;
        outputState.MovementEndState.RemainingMs = 0.f;
    }
    if (motion.bIsDetached == true)
    {
        if (bEnableLegacySurfaceLogs && bIsLoggingSurfaceTransitions==true)
            UE_LOG(LogTemp,Log,TEXT("[SegmentSurface] Lost support -> %s Root=%s Up=%s Heading=%s Advance=%s Corner=%s CornerN=%s CornerD=%.2f"),
                *UnsupportedMovementMode.ToString(),*updated->GetComponentLocation().ToCompactString(),
                *motion.Normal.ToCompactString(),*motion.Heading.ToCompactString(),motion.AdvanceReason,motion.CornerReason,
                *motion.CornerNormal.ToCompactString(),motion.CornerDistance);
    }
    else if (bEnableLegacySurfaceLogs && bReturnToWalking == true && bIsLoggingSurfaceTransitions == true)
    {
        UE_LOG(LogTemp, Log, TEXT("[SegmentSurface] Stable floor -> %s"), *WalkingMovementMode.ToString());
    }
}
