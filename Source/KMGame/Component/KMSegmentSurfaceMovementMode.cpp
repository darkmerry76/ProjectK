#include "Component/KMSegmentSurfaceMovementMode.h"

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

const FName UKMSegmentSurfaceMovementMode::ModeName(TEXT("SegmentSurface"));

UKMSegmentSurfaceMovementMode::UKMSegmentSurfaceMovementMode()
{
    // World queries and swept scene-component movement require the game thread.
    bSupportsAsync = false;
}

namespace
{
    constexpr double SurfaceTolerance = 0.05;
    constexpr int32 MaxSurfaceIterations = 96;
    constexpr double MinFaceDot = 0.65;

    FVector UnitTangent(const FVector& value, const FVector& normal)
    {
        return FVector::VectorPlaneProject(value, normal).GetSafeNormal();
    }

    FVector TransportTangent(const FVector& tangent, const FVector& from, const FVector& to)
    {
        return UnitTangent(FQuat::FindBetweenNormals(from,to).RotateVector(tangent),to);
    }

    // Signed distance along the travel tangent to the center offset of the
    // next face. Works for both inner and outer corners.
    bool DistanceToSurfacePlane(const FVector& position, const FVector& tangent,
        const FVector& surfacePoint, const FVector& surfaceNormal,
        double clearance, double& outDistance)
    {
        const double denominator=FVector::DotProduct(tangent,surfaceNormal);
        if (FMath::Abs(denominator)<0.10) return false;
        outDistance=(clearance-FVector::DotProduct(position-surfacePoint,surfaceNormal))/denominator;
        return FMath::IsFinite(outDistance);
    }

    // The bounding radius is constant through rotation. Using the actual
    // capsule half-height (rather than always its radius) makes an inner
    // corner safe for both horizontal and vertical capsule orientations.
    bool GetSurfaceShape(const UPrimitiveComponent* primitive, FCollisionShape& outShape, double& outRadius)
    {
        if (const UCapsuleComponent* capsule=Cast<UCapsuleComponent>(primitive))
        {
            const double radius=capsule->GetScaledCapsuleRadius();
            const double halfHeight=capsule->GetScaledCapsuleHalfHeight();
            if (radius<=UE_SMALL_NUMBER || halfHeight<radius) return false;
            outShape=FCollisionShape::MakeCapsule(static_cast<float>(radius),static_cast<float>(halfHeight));
            outRadius=halfHeight;
            return true;
        }
        if (const USphereComponent* sphere=Cast<USphereComponent>(primitive))
        {
            const double radius=sphere->GetScaledSphereRadius();
            if (radius<=UE_SMALL_NUMBER) return false;
            outShape=FCollisionShape::MakeSphere(static_cast<float>(radius));
            outRadius=radius;
            return true;
        }
        return false;
    }

    struct FSurfaceQuery
    {
        UWorld& World;
        UPrimitiveComponent& Primitive;
        ECollisionChannel Channel;
        bool bStaticOnly;
        bool bMovementCollision;
        bool bDrawDebug;
        mutable const TCHAR* LastProbeReason=TEXT("NoQuery");
        FCollisionQueryParams Params;
        FCollisionResponseParams Responses;

        FSurfaceQuery(UWorld& world, UPrimitiveComponent& primitive, ECollisionChannel channel,
            bool bStatic, bool bUseMovementCollision, bool bInDrawDebug)
            : World(world),Primitive(primitive),
              Channel(bUseMovementCollision?primitive.GetCollisionObjectType():channel),
              bStaticOnly(bStatic),bMovementCollision(bUseMovementCollision),bDrawDebug(bInDrawDebug),
              Params(SCENE_QUERY_STAT(KMSegmentSurface),false,primitive.GetOwner()),
              Responses(primitive.GetCollisionResponseToChannels())
        {
            Params.AddIgnoredComponent(&primitive);
        }

        bool IsEligibleHit(const FHitResult& hit) const
        {
            if (hit.bBlockingHit==false) { LastProbeReason=TEXT("NoBlockingHit");return false; }
            if (hit.bStartPenetrating) { LastProbeReason=TEXT("StartPenetrating");return false; }
            const UPrimitiveComponent* hitComponent=hit.GetComponent();
            if (hitComponent==nullptr) { LastProbeReason=TEXT("NoHitComponent");return false; }
            if (bStaticOnly && hitComponent->Mobility==EComponentMobility::Movable)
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
            DrawDebugLine(&World,start,end,color,false,0.0f,0,bSweep?3.f:1.5f);
            if (hit.bBlockingHit)
            {
                DrawDebugPoint(&World,hit.ImpactPoint,8.f,color,false,0.f);
                DrawDebugLine(&World,hit.ImpactPoint,hit.ImpactPoint+hit.ImpactNormal*35.0,color,false,0.f,0,2.f);
            }
#endif
        }

        bool Trace(const FVector& start, const FVector& end, FHitResult& outHit) const
        {
            outHit=FHitResult();
            const bool bHit=bMovementCollision
                ? World.LineTraceSingleByChannel(outHit,start,end,Channel,Params,Responses)
                : World.LineTraceSingleByChannel(outHit,start,end,Channel,Params);
            if (bHit==false) LastProbeReason=TEXT("NoBlockingHit");
            const bool bValid=bHit && IsEligibleHit(outHit);
            DrawProbe(start,end,outHit,bValid,false);
            return bValid;
        }

        // The same actual shape/collision responses as movement, not a sphere
        // guessed from the rendered mesh. No filtered obstacles in route-safety tests.
        bool SweepBlocked(const FVector& start,const FVector& end,const FQuat& rotation,
            const FCollisionShape& shape,FHitResult& outHit) const
        {
            outHit=FHitResult();
            const bool bHit=World.SweepSingleByChannel(outHit,start,end,rotation,
                Primitive.GetCollisionObjectType(),shape,Params,Responses);
            const bool bBlocked=bHit && (outHit.bBlockingHit || outHit.bStartPenetrating);
            DrawProbe(start,end,outHit,bBlocked==false,true);
            return bBlocked;
        }

        bool Support(const FVector& center, const FVector& normal, double clearance,
            double reach, FHitResult& outHit) const
        {
            return Trace(center+normal*2.0,center-normal*(clearance+reach),outHit)
                && FVector::DotProduct(outHit.ImpactNormal,normal)>=MinFaceDot;
        }

        bool CanOrient(const FVector& center, const FQuat& rotation, const FCollisionShape& shape) const
        {
            return World.OverlapBlockingTestByChannel(center,rotation,
                Primitive.GetCollisionObjectType(),shape,Params,Responses)==false;
        }
    };

    bool NearSupport(const FSurfaceQuery& query, const FVector& center,
        const FVector& up, const FVector& tangent, double clearance,
        double reach, double skin, FHitResult& outHit)
    {
        const double inset=FMath::Clamp(clearance*0.2,3.0,15.0);
        if (query.Support(center+tangent*(clearance+inset),up,clearance,reach,outHit)==false)
        {
            return false;
        }
        return FVector::DotProduct(outHit.ImpactNormal,up)>0.98
            && FMath::Abs(FVector::DotProduct(center-outHit.ImpactPoint,up)-clearance)
                <=FMath::Max(0.5,skin);
    }

    // Entry and return tests share the same offset-plane geometry as the
    // movement solver. They must not transition on an unrelated visibility hit.
    bool ConfirmCornerPose(const FSurfaceQuery& query,const FVector& center,
        const FVector& up,const FVector& heading,const FHitResult& face,
        double cornerDistance,const FCollisionShape& shape,double clearance,
        double reach,double skin,const TCHAR** outReason=nullptr)
    {
        const auto Report=[&](bool bAccepted,const TCHAR* reason)
        {
            if (outReason!=nullptr) *outReason=reason;
            return bAccepted;
        };
        const FVector newNormal=face.ImpactNormal.GetSafeNormal();
        const FVector newHeading=TransportTangent(heading,up,newNormal);
        if (newHeading.IsNearlyZero()) return Report(false,TEXT("CornerTangentInvalid"));
        const FVector corner=center+heading*cornerDistance;
        const FQuat target=FRotationMatrix::MakeFromXZ(newHeading,newNormal).ToQuat();
        if (query.CanOrient(corner,target,shape)==false) return Report(false,TEXT("CornerOrientationBlocked"));
        FHitResult confirmed;
        const bool bDirect=query.Support(corner+newHeading*2.0,newNormal,clearance,reach,confirmed);
        const bool bNear=bDirect==false
            && NearSupport(query,corner,newNormal,newHeading,clearance,reach,skin,confirmed);
        if (bDirect==false && bNear==false) return Report(false,TEXT("CornerSupportMissing"));
        if (FVector::DotProduct(confirmed.ImpactNormal,newNormal)<=0.98) return Report(false,TEXT("CornerNormalMismatch"));
        return Report(true,TEXT("CornerPoseAccepted"));
    }

    struct FLowStepPlan
    {
        double ApproachDistance=0.0;
        double CrossDistance=0.0;
        double BaseHeight=0.0;
        double TargetHeight=0.0;
    };

    // For a ledge whose top is at or below capsule-center height, rotating
    // the complete capsule onto the short face is geometrically inappropriate.
    // Verify a collision-free upright approach, rise and crossing instead.
    bool FindLowStepPlan(const FSurfaceQuery& query,const FVector& position,
        const FVector& up,const FVector& heading,const FCollisionShape& shape,
        double clearance,double reach,double skin,double lookAhead,
        double minClimbDot,double maxRiseSetting,double minRise,FLowStepPlan& outPlan,
        const TCHAR*& outReason)
    {
        outReason=TEXT("NoLowStep");
        if (FVector::DotProduct(up,FVector::UpVector)<0.999 || heading.IsNearlyZero()) return false;
        const double maxRise=FMath::Min(maxRiseSetting,clearance+FMath::Max(5.0,skin*2.0));
        if (maxRise<minRise) return false;

        // Extended only for an ongoing rise; reevaluate geometry each frame.
        // Once the center crosses the lip, the upper floor becomes the base.
        FHitResult floor;
        if (query.Support(position,up,clearance,reach+maxRise,floor)==false
            || FVector::DotProduct(floor.ImpactNormal,up)<0.95)
        {
            outReason=TEXT("StepNoBaseFloor");
            return false;
        }
        const double baseHeight=floor.ImpactPoint.Z+clearance;
        if (position.Z>baseHeight+maxRise+skin) return false;
        FVector baseCenter=position;
        baseCenter.Z=baseHeight;

        // Probe several heights below and around center, not just a center ray.
        FHitResult face;
        double cornerDistance=0.0;
        bool bFoundFace=false;
        const double fractions[]={0.12,0.32,0.60,0.90,1.0};
        for (double fraction : fractions)
        {
            const FVector from=baseCenter-up*(clearance-FMath::Max(2.0,clearance*fraction));
            FHitResult candidate;
            if (query.Trace(from,from+heading*(clearance+lookAhead),candidate)==false) continue;
            const FVector normal=candidate.ImpactNormal.GetSafeNormal();
            const double dot=FVector::DotProduct(up,normal);
            double distance=0.0;
            if (FMath::Abs(dot)<=minClimbDot && FVector::DotProduct(heading,normal)<-0.10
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
            outReason=TEXT("StepNoFrontFace");
            return false;
        }

        // Find the actual adjacent top, not an unrelated overhead surface.
        // The adjacent samples must be level. Modular top/faces may be separate
        // static components; actual sweep clearance is still required.
        const double inset=FMath::Clamp(clearance*0.2,3.0,15.0);
        FVector topSample=face.ImpactPoint+heading*inset;
        topSample.Z=floor.ImpactPoint.Z+maxRise+2.0;
        FHitResult top;
        if (query.Trace(topSample,topSample-up*(maxRise+2.0-minRise*0.5),top)==false
            || FVector::DotProduct(top.ImpactNormal,up)<0.95)
        {
            outReason=TEXT("StepNoAdjacentTop");
            return false;
        }

        const double rise=top.ImpactPoint.Z-floor.ImpactPoint.Z;
        if (rise<minRise || rise>maxRise)
        {
            outReason=TEXT("StepHeightOutsideRange");
            return false;
        }
        FVector secondSample=topSample+heading*FMath::Clamp(clearance*0.35,3.0,25.0);
        FHitResult secondTop;
        if (query.Trace(secondSample,secondSample-up*(maxRise+2.0-minRise*0.5),secondTop)==false
            || FVector::DotProduct(secondTop.ImpactNormal,up)<0.95
            || FMath::Abs(secondTop.ImpactPoint.Z-top.ImpactPoint.Z)>FMath::Max(2.0,skin))
        {
            outReason=TEXT("StepTopTooNarrow");
            return false;
        }

        const double targetHeight=top.ImpactPoint.Z+clearance;
        if (position.Z>targetHeight+skin)
        {
            outReason=TEXT("StepAboveTop");
            return false;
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
        if (query.CanOrient(liftEnd,orientation,shape)==false
            || query.CanOrient(crossEnd,orientation,shape)==false
            || ((liftEnd-liftStart).Size()>SurfaceTolerance
                && query.SweepBlocked(liftStart,liftEnd,orientation,shape,blocked))
            || ((crossEnd-liftEnd).Size()>SurfaceTolerance
                && query.SweepBlocked(liftEnd,crossEnd,orientation,shape,blocked)))
        {
            outReason=TEXT("StepRouteBlocked");
            return false;
        }

        outPlan.ApproachDistance=approach;
        outPlan.CrossDistance=cross;
        outPlan.BaseHeight=baseHeight;
        outPlan.TargetHeight=targetHeight;
        outReason=TEXT("StepOverAccepted");
#if ENABLE_DRAW_DEBUG
        if (query.bDrawDebug)
        {
            DrawDebugLine(&query.World,liftStart,liftEnd,FColor::Magenta,false,0.f,0,4.f);
            DrawDebugLine(&query.World,liftEnd,crossEnd,FColor::Magenta,false,0.f,0,4.f);
        }
#endif
        return true;
    }

    bool FindWalkingEntry(const FSurfaceQuery& query,const FVector& position,
        const FVector& up,const FVector& heading,const FCollisionShape& shape,
        double clearance,double reach,double skin,double lookAhead,
        double minClimbDot,double minTurnDot,const TCHAR*& outReason)
    {
        outReason=TEXT("HeadingOrUpInvalid");
        if (heading.IsNearlyZero() || FVector::DotProduct(up,FVector::UpVector)<0.98) return false;
        FHitResult floor;
        if (query.Support(position,up,clearance,reach,floor)==false
            || FVector::DotProduct(floor.ImpactNormal,FVector::UpVector)<0.85)
        {
            outReason=query.LastProbeReason;
            return false;
        }

        // Account for Walking's floor gap before testing a future rotated pose.
        const double distance=FVector::DotProduct(position-floor.ImpactPoint,up);
        const double correction=clearance-distance;
        if (FMath::Abs(correction)>reach) {outReason=TEXT("FloorCorrectionTooFar");return false;}
        const FVector center=position+up*correction;

        FHitResult face;
        double cornerDistance=0.0;
        outReason=TEXT("NoClimbFrontHit");
        if (query.Trace(center,center+heading*(clearance+lookAhead),face))
        {
            outReason=TEXT("FrontCornerRejected");
            const FVector faceNormal=face.ImpactNormal.GetSafeNormal();
            const double alignment=FVector::DotProduct(up,faceNormal);
            // Negative distance is valid if ordinary Walking already met the
            // physical wall before the padded surface solver took ownership.
            if (alignment>=minTurnDot && alignment<=minClimbDot
                && FVector::DotProduct(heading,faceNormal)<-0.10
                && DistanceToSurfacePlane(center,heading,face.ImpactPoint,faceNormal,clearance,cornerDistance)
                && cornerDistance>=-clearance && cornerDistance<=lookAhead
                && ConfirmCornerPose(query,center,up,heading,face,cornerDistance,shape,clearance,reach,skin,&outReason))
            {
                outReason=TEXT("WallAccepted");
                return true;
            }
        }
        else if (query.LastProbeReason!=nullptr)
        {
            outReason=query.LastProbeReason;
        }

        // A top or elevated platform can hand over to Walking. Re-enter Surface
        // at its outward edge only when the actual adjoining side is confirmed.
        FHitResult aheadFloor;
        const bool bFlatAhead=query.Support(center+heading*lookAhead,up,clearance,reach,aheadFloor)
            && FVector::DotProduct(aheadFloor.ImpactNormal,up)>0.95
            && FMath::Abs(FVector::DotProduct(center-aheadFloor.ImpactPoint,up)-clearance)<=FMath::Max(5.0,skin*2.0);
        if (bFlatAhead) return false;

        const double inset=FMath::Clamp(clearance*0.2,3.0,15.0);
        const double span=clearance+reach+lookAhead;
        const FVector from=center+heading*span-up*(clearance+inset);
        FHitResult outer;
        if (query.Trace(from,from-heading*(2.0*span),outer)==false) return false;
        const FVector faceNormal=outer.ImpactNormal.GetSafeNormal();
        const double alignment=FVector::DotProduct(up,faceNormal);
        const bool bAccepted=alignment>=minTurnDot && alignment<=minClimbDot
            && FVector::DotProduct(faceNormal,heading)>0.65
            && DistanceToSurfacePlane(center,heading,outer.ImpactPoint,faceNormal,clearance,cornerDistance)
            && cornerDistance>=-SurfaceTolerance*4.0 && cornerDistance<=lookAhead+clearance
            && ConfirmCornerPose(query,center,up,heading,outer,cornerDistance,shape,clearance,reach,skin);
        outReason=bAccepted?TEXT("OuterCornerAccepted"):TEXT("OuterCornerRejected");
        return bAccepted;
    }

    bool HasStableWalkingFloor(const FSurfaceQuery& query,const FVector& position,
        const FVector& normal,const FVector& heading,double clearance,double reach,
        double skin,double clearDistance)
    {
        if (FVector::DotProduct(normal,FVector::UpVector)<0.999 || heading.IsNearlyZero()) return false;
        const FVector forward=UnitTangent(heading,FVector::UpVector);
        if (forward.IsNearlyZero()) return false;
        const double distance=FMath::Max(clearDistance,clearance);
        FHitResult hit;
        if (query.Trace(position,position+forward*(clearance+distance),hit)) return false;
        // Require direct, level support along the future footprint. A single
        // probe beyond a gap is not a safe Walking handoff.
        for (int32 index=0;index<=4;++index)
        {
            const FVector sample=position+forward*(distance*static_cast<double>(index)/4.0);
            if (query.Support(sample,FVector::UpVector,clearance,reach,hit)==false
                || FVector::DotProduct(hit.ImpactNormal,FVector::UpVector)<0.98
                || FMath::Abs(sample.Z-hit.ImpactPoint.Z-clearance)>FMath::Max(5.0,skin*2.0))
            {
                return false;
            }
        }
        return true;
    }
}

bool UKMSegmentSurfaceMovementMode::CanEnterFromWalking(const FSimulationTickParams& params,const TCHAR** outReason) const
{
    const auto Report=[&](bool bResult,const TCHAR* reason)
    {
        if (outReason!=nullptr) *outReason=reason;
        return bResult;
    };
    if (IsInGameThread()==false) return Report(false,TEXT("NotGameThread"));
    USceneComponent* updated=params.MovingComps.UpdatedComponent.Get();
    UPrimitiveComponent* primitive=params.MovingComps.UpdatedPrimitive.Get();
    if (updated==nullptr || primitive==nullptr || updated!=primitive
        || updated->GetWorld()==nullptr || primitive->IsQueryCollisionEnabled()==false)
    {
        return Report(false,TEXT("UpdatedPrimitiveOrQueryInvalid"));
    }

    const FCharacterDefaultInputs* inputs=params.StartState.InputCmd.InputCollection.FindDataByType<FCharacterDefaultInputs>();
    if (inputs==nullptr || inputs->GetMoveInputType()==EMoveInputType::None
        || inputs->GetMoveInputType()==EMoveInputType::Invalid)
    {
        return Report(false,TEXT("NoCharacterInput"));
    }
    const FVector input=inputs->GetMoveInput_WorldSpace();
    if (input.ContainsNaN() || input.SizeSquared()<=0.0001) return Report(false,TEXT("ZeroOrInvalidInput"));
    const FVector up=updated->GetComponentQuat().GetAxisZ();
    const FVector heading=UnitTangent(input,up);
    if (heading.IsNearlyZero()) return Report(false,TEXT("ZeroTangent"));

    FCollisionShape shape;
    double radius=0.0;
    if (GetSurfaceShape(primitive,shape,radius)==false) return Report(false,TEXT("UnsupportedCollisionShape"));
    const double skin=FMath::Clamp(static_cast<double>(SurfaceSkin),0.5,20.0);
    const double clearance=radius+skin;
    const double reach=FMath::Clamp(static_cast<double>(SurfaceProbeReach),5.0,300.0);
    const double dt=FMath::Max(0.0,static_cast<double>(params.TimeStep.StepMs)*0.001);
    // Even a high-speed Walking tick must be intercepted before it reaches
    // the wall. Use the requested input, not a blocked Walking velocity.
    const double speed=FMath::Max(static_cast<double>(MaxMoveSpeed),params.ProposedMove.LinearVelocity.Size());
    const double lookAhead=FMath::Clamp(FMath::Max(static_cast<double>(EntryLookAhead),speed*dt+5.0),5.0,300.0);
    const double minTurnDot=FMath::Cos(FMath::DegreesToRadians(FMath::Clamp(static_cast<double>(MaxSurfaceTurnAngle),1.0,120.0)));
    const double climbDot=FMath::Cos(FMath::DegreesToRadians(FMath::Clamp(static_cast<double>(MinClimbAngle),1.0,89.0)));
    FSurfaceQuery query(*updated->GetWorld(),*primitive,SurfaceTraceChannel,bIsStaticSurfaceOnly,bIsUsingMovementCollision,DrawSurfaceProbeDebug);
    const FVector position=updated->GetComponentLocation();
    // Actual primitive sweep catches an obstacle below the center ray.
    FHitResult sweepHit;
    const bool bSweepBlocked=query.SweepBlocked(position,position+heading*(lookAhead+clearance),
        updated->GetComponentQuat(),shape,sweepHit);
    const TCHAR* reason=TEXT("NoSurface");
    if (FindWalkingEntry(query,position,up,heading,shape,clearance,reach,skin,lookAhead,climbDot,minTurnDot,reason))
        return Report(true,reason);

    if (bIsStepOverEnabled && bSweepBlocked)
    {
        FLowStepPlan plan;const TCHAR* stepReason=TEXT("NoStep");
        if (FindLowStepPlan(query,position,up,heading,shape,clearance,reach,skin,lookAhead,
            climbDot,FMath::Max(1.0,static_cast<double>(MaxStepOverHeight)),
            FMath::Max(0.5,static_cast<double>(MinStepOverHeight)),plan,stepReason))
        {
            return Report(true,stepReason);
        }
        // Keep a specific failed high-wall rotation/support check visible;
        // ordinary no-center-hit cases report the step-over rejection instead.
        if (FCString::Strncmp(reason,TEXT("Corner"),6)==0) return Report(false,reason);
        return Report(false,stepReason);
    }
    return Report(false,reason);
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
    double wantedSpeed=0.0;
    if (input.ContainsNaN()==false && inputs->GetMoveInputType()!=EMoveInputType::None
        && inputs->GetMoveInputType()!=EMoveInputType::Invalid)
    {
        wantedSpeed=inputs->GetMoveInputType()==EMoveInputType::Velocity
            ? FMath::Min(input.Size(),maxSpeed) : FMath::Clamp(input.Size(),0.0,1.0)*maxSpeed;
    }
    FVector heading=UnitTangent(input,normal);
    // A world-forward command into the wall represents continued progress
    // around the corner, not a request to push the collision capsule through.
    if (heading.IsNearlyZero() && (FVector::DotProduct(input,normal)<-UE_SMALL_NUMBER
        || (FMath::Abs(normal.Z)<0.65 && input.IsNearlyZero()==false)))
        heading=UnitTangent(forward,normal);
    if (heading.IsNearlyZero()) wantedSpeed=0.0;
    const FVector desired=heading*wantedSpeed;
    const FVector priorVelocity=state->GetVelocity_WorldSpace();
    FVector old=FVector::VectorPlaneProject(priorVelocity,normal).GetClampedToMaxSize(maxSpeed);
    if (wantedSpeed>UE_SMALL_NUMBER && bIsStepOverEnabled
        && FVector::DotProduct(normal,FVector::UpVector)>0.999 && priorVelocity.Z>0.0
        && FVector::DotProduct(heading,old)>=0.0)
    {
        const double speed=FMath::Min(maxSpeed,priorVelocity.Size());
        if (speed>old.Size()) old=heading*speed;
    }
    const double dt=FMath::Max(0.0,static_cast<double>(timeStep.StepMs)*0.001);
    const double rate=FMath::Max(1.0,static_cast<double>(wantedSpeed>UE_SMALL_NUMBER?Acceleration:Deceleration));
    outProposedMove.LinearVelocity=old+(desired-old).GetClampedToMaxSize(rate*dt);
    outProposedMove.AngularVelocityDegrees=FVector::ZeroVector;
    outProposedMove.DirectionIntent=heading*(wantedSpeed/maxSpeed);
    outProposedMove.bHasDirIntent=wantedSpeed>UE_SMALL_NUMBER;
}

void UKMSegmentSurfaceMovementMode::SimulationTick_Implementation(const FSimulationTickParams& params,
    FMoverTickEndData& outputState)
{
    const FMoverDefaultSyncState* start=params.StartState.SyncState.SyncStateCollection.FindDataByType<FMoverDefaultSyncState>();
    FMoverDefaultSyncState& output=outputState.SyncState.SyncStateCollection.FindOrAddMutableDataByType<FMoverDefaultSyncState>();
    if (start==nullptr) return;
    output=*start;
    const double dt=FMath::Max(0.0,static_cast<double>(params.TimeStep.StepMs)*0.001);
    if (dt<=UE_SMALL_NUMBER) return;

    // MovingComps is empty in asynchronous simulation. This mode must not
    // access UWorld or mutate a component from that worker-thread path.
    USceneComponent* updated=params.MovingComps.UpdatedComponent.Get();
    UPrimitiveComponent* primitive=params.MovingComps.UpdatedPrimitive.Get();
    if (IsInGameThread()==false || updated==nullptr || primitive==nullptr
        || updated!=primitive || updated->GetWorld()==nullptr)
    {
        output.SetTransforms_WorldSpace(start->GetLocation_WorldSpace(),start->GetOrientation_WorldSpace(),
            FVector::ZeroVector,FVector::ZeroVector,nullptr,NAME_None);
        output.MoveDirectionIntent=FVector::ZeroVector;
        return;
    }

    FCollisionShape shape;
    double radius=0.0;
    if (GetSurfaceShape(primitive,shape,radius)==false || primitive->IsQueryCollisionEnabled()==false)
    {
        output.SetTransforms_WorldSpace(updated->GetComponentLocation(),updated->GetComponentRotation(),
            FVector::ZeroVector,FVector::ZeroVector,nullptr,NAME_None);
        output.MoveDirectionIntent=FVector::ZeroVector;
        return;
    }

    const double skin=FMath::Clamp(static_cast<double>(SurfaceSkin),0.5,20.0);
    const double clearance=radius+skin;
    const double reach=FMath::Clamp(static_cast<double>(SurfaceProbeReach),5.0,300.0);
    const double minTurnDot=FMath::Cos(FMath::DegreesToRadians(FMath::Clamp(static_cast<double>(MaxSurfaceTurnAngle),1.0,120.0)));
    const double maxSlice=FMath::Clamp(static_cast<double>(MaxSubstepDistance),1.0,50.0);
    FSurfaceQuery query(*updated->GetWorld(),*primitive,SurfaceTraceChannel,bIsStaticSurfaceOnly,bIsUsingMovementCollision,DrawSurfaceProbeDebug);
    FMovementRecord record;
    record.SetDeltaSeconds(static_cast<float>(dt));
    FVector normal=updated->GetComponentQuat().GetAxisZ();
    FVector heading=UnitTangent(params.ProposedMove.LinearVelocity,normal);
    const double travelSpeed=FVector::VectorPlaneProject(params.ProposedMove.LinearVelocity,normal).Size();
    if (heading.IsNearlyZero()) heading=UnitTangent(updated->GetComponentQuat().GetAxisX(),normal);
    double remaining=travelSpeed*dt;
    double movedDistance=0.0;
    bool bDetach=false;
    bool bBlocked=false;

    auto Move = [&](const FVector& delta, const FQuat& rotation)
    {
        FHitResult hit;
        const FVector before=updated->GetComponentLocation();
        // UE 5.8 movement-record overload; do not slide across an
        // unclassified face because this mode explicitly selects the corner.
        UMovementUtils::TrySafeMoveAndSlideUpdatedComponent(params.MovingComps,delta,rotation,true,
            hit,ETeleportType::None,record,false);
        const FVector actual=updated->GetComponentLocation()-before;
        return hit.bStartPenetrating==false && hit.bBlockingHit==false
            && (actual-delta).Size()<=SurfaceTolerance*4.0;
    };
    auto RotateTo = [&](const FVector& newNormal,const FVector& newHeading)
    {
        if (newHeading.IsNearlyZero()) return false;
        const FQuat target=FRotationMatrix::MakeFromXZ(newHeading,newNormal).ToQuat();
        const FQuat current=updated->GetComponentQuat();
        // A no-op orientation must not be rejected simply because the
        // capsule is at Walking's contact offset.
        if (FVector::DotProduct(current.GetAxisZ(),newNormal)>0.99999
            && FVector::DotProduct(current.GetAxisX(),newHeading)>0.99999)
        {
            return true;
        }
        if (query.CanOrient(updated->GetComponentLocation(),target,shape)==false) return false;
        if (Move(FVector::ZeroVector,target)==false) return false;
        // The component, rather than a requested orientation, is authoritative.
        return FVector::DotProduct(updated->GetComponentQuat().GetAxisZ(),newNormal)>0.999;
    };
    // Just past a convex corner the capsule center can be one radius
    // outside the new face. Its leading extent is still over that face.
    // Accept that nearby plane only at the committed offset, never a gap
    // with a different height or orientation.
    auto HasNearSupport = [&](const FVector& center,const FVector& up,const FVector& tangent,FHitResult& hit)
    {
        return NearSupport(query,center,up,tangent,clearance,reach,skin,hit);
    };
    auto Step = [&](double distance)
    {
        if (distance<=SurfaceTolerance) return true;
        const FVector before=updated->GetComponentLocation();
        const bool bMoved=Move(heading*distance,updated->GetComponentQuat());
        const double progressed=FMath::Clamp(FVector::DotProduct(updated->GetComponentLocation()-before,heading),0.0,distance);
        remaining=FMath::Max(0.0,remaining-progressed);
        movedDistance+=progressed;
        return bMoved && progressed>=distance-SurfaceTolerance*4.0;
    };

    FLowStepPlan lowStep;
    const TCHAR* lowStepReason=TEXT("NoStep");
    const double climbDot=FMath::Cos(FMath::DegreesToRadians(FMath::Clamp(static_cast<double>(MinClimbAngle),1.0,89.0)));
    const double stepLookAhead=FMath::Clamp(FMath::Max(static_cast<double>(EntryLookAhead),travelSpeed*dt+5.0),5.0,300.0);
    const bool bLowStep=bIsStepOverEnabled && FVector::DotProduct(normal,FVector::UpVector)>0.999
        && FindLowStepPlan(query,updated->GetComponentLocation(),normal,heading,shape,
            clearance,reach,skin,stepLookAhead,climbDot,FMath::Max(1.0,static_cast<double>(MaxStepOverHeight)),
            FMath::Max(0.5,static_cast<double>(MinStepOverHeight)),lowStep,lowStepReason);
    double liftedDistance=0.0;

    FHitResult support;
    bool bSupported=false;
    if (bLowStep)
    {
        // Preserve progress while the capsule is still outside the top's
        // footprint. Ordinary floor adhesion would pull it back down.
        bSupported=true;
        const double baseCorrection=lowStep.BaseHeight-updated->GetComponentLocation().Z;
        if (baseCorrection>SurfaceTolerance)
        {
            const double limit=FMath::Max(0.0,static_cast<double>(MaxContactCorrectionSpeed))*dt;
            if (Move(normal*FMath::Min(limit,baseCorrection),updated->GetComponentQuat())==false)
                bBlocked=true;
        }
        if (remaining>SurfaceTolerance && bBlocked==false)
        {
            if (RotateTo(normal,heading)==false) bBlocked=true;
            const double approach=FMath::Min(remaining,lowStep.ApproachDistance);
            if (bBlocked==false && Step(approach)==false) bBlocked=true;
            if (bBlocked==false && remaining>SurfaceTolerance && approach>=lowStep.ApproachDistance-SurfaceTolerance)
            {
                const double rise=FMath::Max(0.0,lowStep.TargetHeight-updated->GetComponentLocation().Z);
                const double lift=FMath::Min(remaining,rise);
                if (lift>SurfaceTolerance)
                {
                    const FVector before=updated->GetComponentLocation();
                    const bool bMoved=Move(normal*lift,updated->GetComponentQuat());
                    liftedDistance=FMath::Clamp(updated->GetComponentLocation().Z-before.Z,0.0,lift);
                    remaining=FMath::Max(0.0,remaining-liftedDistance);
                    if (bMoved==false) bBlocked=true;
                }
                if (bBlocked==false && remaining>SurfaceTolerance
                    && updated->GetComponentLocation().Z>=lowStep.TargetHeight-SurfaceTolerance)
                {
                    const double cross=FMath::Max(0.0,lowStep.CrossDistance-approach);
                    if (Step(FMath::Min(remaining,cross))==false) bBlocked=true;
                }
            }
        }
        // Reevaluate the actual geometry next simulation tick.
        remaining=0.0;
    }
    else
    {
    // Preserve the tested V4.03 high-wall and convex-corner solver.
    bSupported=query.Support(updated->GetComponentLocation(),normal,clearance,reach,support);
    if (bSupported==false)
        bSupported=HasNearSupport(updated->GetComponentLocation(),normal,heading,support);
    if (bSupported)
    {
        const double distance=FVector::DotProduct(updated->GetComponentLocation()-support.ImpactPoint,normal);
        const double correctionLimit=FMath::Max(0.0,static_cast<double>(MaxContactCorrectionSpeed))*dt;
        const double correction=FMath::Clamp(clearance-distance,-correctionLimit,correctionLimit);
        if (FMath::Abs(correction)>SurfaceTolerance)
            Move(normal*correction,updated->GetComponentQuat());
    }
    if (remaining<=SurfaceTolerance)
    {
        bDetach=bSupported==false;
    }
    else if (RotateTo(normal,heading)==false)
    {
        bBlocked=true;
    }

    for (int32 iteration=0;iteration<MaxSurfaceIterations && remaining>SurfaceTolerance
        && bDetach==false && bBlocked==false;++iteration)
    {
        const FVector position=updated->GetComponentLocation();
        const double slice=FMath::Min(remaining,maxSlice);
        bSupported=query.Support(position,normal,clearance,reach,support);
        if (bSupported==false) bSupported=HasNearSupport(position,normal,heading,support);
        FHitResult forwardHit;
        FHitResult nextSupport;
        FHitResult candidate;
        bool bCandidate=false;
        bool bInner=false;
        double cornerDistance=0.0;

        // Inner corner: a collision-blocking face in front. Compute its
        // capsule-center offset before trying the actual swept move.
        if (query.Trace(position,position+heading*(clearance+slice+reach),forwardHit))
        {
            const FVector face=forwardHit.ImpactNormal.GetSafeNormal();
            const double alignment=FVector::DotProduct(normal,face);
            if (alignment>=minTurnDot && alignment<0.995
                && FVector::DotProduct(heading,face)<-0.10
                && DistanceToSurfacePlane(position,heading,forwardHit.ImpactPoint,face,clearance,cornerDistance)
                && cornerDistance>=-clearance)
            {
                bCandidate=true;bInner=true;candidate=forwardHit;
            }
        }

        const bool bNextSupport=query.Support(position+heading*slice,normal,clearance,reach,nextSupport);
        FHitResult bridgeSupport;
        const bool bBridgeSupport=bNextSupport==false && HasNearSupport(position+heading*slice,normal,heading,bridgeSupport);
        // Outer corner: the next point loses this face. Look around it for
        // the adjoining outward-facing top/side. Never bridge an empty gap.
        if (bCandidate==false && ((bNextSupport==false && bBridgeSupport==false) || bSupported==false))
        {
            const double inset=FMath::Clamp(clearance*0.2,3.0,15.0);
            const FVector from=position+heading*(clearance+reach+slice)-normal*(clearance+inset);
            FHitResult outerHit;
            if (query.Trace(from,from-heading*(2.0*(clearance+reach+slice)),outerHit))
            {
                const FVector face=outerHit.ImpactNormal.GetSafeNormal();
                const double alignment=FVector::DotProduct(normal,face);
                double distance=0.0;
                if (alignment>=minTurnDot && alignment<0.995
                    && FVector::DotProduct(face,heading)>0.65
                    && DistanceToSurfacePlane(position,heading,outerHit.ImpactPoint,face,clearance,distance)
                    && distance>=-SurfaceTolerance*4.0 && distance<=clearance+reach+slice)
                {
                    cornerDistance=distance;bCandidate=true;candidate=outerHit;
                }
            }
        }

        if (bCandidate && cornerDistance<=slice+SurfaceTolerance)
        {
            // Walking can be closer to a wall than our rotation clearance.
            // Back out with an actual swept move before attempting the turn.
            // This is contact correction, not positive traveled distance.
            if (bInner && cornerDistance<-SurfaceTolerance)
            {
                if (Move(heading*cornerDistance,updated->GetComponentQuat())==false)
                {
                    bBlocked=true;break;
                }
            }
            const double distance=FMath::Clamp(cornerDistance,0.0,slice);
            if (Step(distance)==false) { bBlocked=true;break; }
            const FVector newNormal=candidate.ImpactNormal.GetSafeNormal();
            const FVector newHeading=TransportTangent(heading,normal,newNormal);
            // Verify the new face at the committed corner before rotating.
            // The old/new offset planes are both outside the bounding sphere.
            FHitResult confirmed;
            const FVector center=updated->GetComponentLocation();
            const bool bNewDirect=query.Support(center+newHeading*FMath::Min(maxSlice,2.0),newNormal,clearance,reach,confirmed);
            const bool bNewConfirmed=bNewDirect || HasNearSupport(center,newNormal,newHeading,confirmed);
            if (bNewConfirmed==false || FVector::DotProduct(confirmed.ImpactNormal,newNormal)<0.98
                || RotateTo(newNormal,newHeading)==false)
            {
                bBlocked=true;break;
            }
            normal=newNormal;heading=newHeading;
            continue;
        }

        // Stay on a verified face. A confirmed convex corner may temporarily
        // have no direct normal ray as the center rounds the padded edge.
        if (bNextSupport==false && bBridgeSupport==false && (bCandidate==false || bInner==true))
        {
            const bool bShortFloorHandoff=bCandidate && bInner
                && FMath::Abs(normal.Z)<0.2 && heading.Z<-0.8
                && candidate.ImpactNormal.Z>0.98
                && cornerDistance>=0.0 && cornerDistance<=clearance*0.5
                && ConfirmCornerPose(query,position,normal,heading,candidate,
                    cornerDistance,shape,clearance,reach,skin);
            if (bShortFloorHandoff==false)
            {
                bDetach=bSupported==false;
                break;
            }
        }

        // Gradual surface changes (ramps) can be aligned after a safe move;
        // abrupt corners are handled by the offset-plane path above.
        if (Step(slice)==false) { bBlocked=true;break; }
        if (bNextSupport)
        {
            const FVector newNormal=nextSupport.ImpactNormal.GetSafeNormal();
            const double dot=FVector::DotProduct(normal,newNormal);
            if (dot>=0.98 && dot<0.9999)
            {
                const FVector newHeading=TransportTangent(heading,normal,newNormal);
                if (RotateTo(newNormal,newHeading))
                {
                    normal=newNormal;heading=newHeading;
                }
            }
            // Correct toward the verified surface using bounded swept
            // non-propulsive motion, not a teleport or an artificial velocity.
            const double correction=clearance-FVector::DotProduct(
                updated->GetComponentLocation()-nextSupport.ImpactPoint,normal);
            if (FMath::Abs(correction)>SurfaceTolerance && FMath::Abs(correction)<=reach)
            {
                const double maxCorrection=FMath::Max(0.0,static_cast<double>(MaxContactCorrectionSpeed))
                    *slice/FMath::Max(1.0,travelSpeed);
                if (Move(normal*FMath::Clamp(correction,-maxCorrection,maxCorrection),updated->GetComponentQuat())==false)
                {
                    bBlocked=true;break;
                }
            }
        }
    }

    }

    if (LogSurfaceEvaluation && IsInGameThread())
    {
        const double now=FPlatformTime::Seconds();
        if (now>=NextSurfaceDebugTime)
        {
            NextSurfaceDebugTime=now+FMath::Max(0.1,static_cast<double>(SurfaceDebugInterval));
            UE_LOG(LogTemp,Log,TEXT("[SegmentSurface][Sim] Step=%d StepReason=%s Supported=%d Blocked=%d Detach=%d Root=%s Speed=%.1f"),
                static_cast<int32>(bLowStep),lowStepReason,static_cast<int32>(bSupported),
                static_cast<int32>(bBlocked),static_cast<int32>(bDetach),
                *updated->GetComponentLocation().ToString(),travelSpeed);
        }
    }

    // Return only to a stable upright floor with sufficient free space.
    // At a padded corner, direct support is absent and Surface stays active.
    // Wide obstacle tops can return to Walking; the same entry transition
    // takes over again before a confirmed descending side.
    bool bReturnToWalking=false;
    if (bLowStep==false && bDetach==false && bBlocked==false && bIsReturningToWalking==true
        && WalkingMovementMode.IsNone()==false
        && HasStableWalkingFloor(query,updated->GetComponentLocation(),normal,heading,
            clearance,reach,skin,FMath::Max(static_cast<double>(WalkingReturnClearance),
                FMath::Max(static_cast<double>(EntryLookAhead),travelSpeed*dt+5.0))))
    {
        const FVector walkingHeading=UnitTangent(heading,FVector::UpVector);
        bReturnToWalking=RotateTo(FVector::UpVector,walkingHeading);
        if (bReturnToWalking)
        {
            normal=FVector::UpVector;
            heading=walkingHeading;
        }
    }

    // Recreate velocity from committed traveled distance in the FINAL
    // tangent. Contact correction and rotation are not forward drive.
    const FVector velocity=(heading*movedDistance+FVector::UpVector*liftedDistance)/dt;
    output.SetTransforms_WorldSpace(updated->GetComponentLocation(),updated->GetComponentRotation(),
        velocity,FVector::ZeroVector,nullptr,NAME_None);
    output.MoveDirectionIntent=params.ProposedMove.bHasDirIntent
        ? heading*FMath::Clamp(params.ProposedMove.DirectionIntent.Size(),0.0,1.0) : FVector::ZeroVector;
    if (bDetach==true && UnsupportedMovementMode.IsNone()==false)
    {
        outputState.MovementEndState.NextModeName=UnsupportedMovementMode;
        outputState.MovementEndState.RemainingMs=0.f;
        if (bIsLoggingSurfaceTransitions)
            UE_LOG(LogTemp,Log,TEXT("[SegmentSurface] Lost support -> %s"),*UnsupportedMovementMode.ToString());
    }
    else if (bReturnToWalking)
    {
        outputState.MovementEndState.NextModeName=WalkingMovementMode;
        outputState.MovementEndState.RemainingMs=0.f;
        if (bIsLoggingSurfaceTransitions)
            UE_LOG(LogTemp,Log,TEXT("[SegmentSurface] Stable floor -> %s"),*WalkingMovementMode.ToString());
    }
}
