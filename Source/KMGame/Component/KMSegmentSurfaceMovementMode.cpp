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

const FName UKMSegmentSurfaceMovementMode::ModeName(TEXT("SegmentSurface"));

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
        FCollisionQueryParams Params;
        FCollisionResponseParams Responses;

        FSurfaceQuery(UWorld& world, UPrimitiveComponent& primitive, ECollisionChannel channel, bool bInStaticOnly)
            : World(world),Primitive(primitive),Channel(channel),bStaticOnly(bInStaticOnly),
              Params(SCENE_QUERY_STAT(KMSegmentSurface),false,primitive.GetOwner()),
              Responses(primitive.GetCollisionResponseToChannels())
        {
            Params.AddIgnoredComponent(&primitive);
        }

        bool Trace(const FVector& start, const FVector& end, FHitResult& outHit) const
        {
            outHit=FHitResult();
            if (World.LineTraceSingleByChannel(outHit,start,end,Channel,Params)==false
                || outHit.bBlockingHit==false || outHit.bStartPenetrating==true) return false;
            const UPrimitiveComponent* hitComponent=outHit.GetComponent();
            if (hitComponent==nullptr || (bStaticOnly && hitComponent->Mobility!=EComponentMobility::Static)) return false;
            // Never use a visibility-only trigger or a surface ignored by
            // the actual movement primitive as an adhesion target.
            return hitComponent->GetCollisionResponseToChannel(Primitive.GetCollisionObjectType())==ECR_Block
                && Primitive.GetCollisionResponseToChannel(hitComponent->GetCollisionObjectType())==ECR_Block;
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
    const FVector old=FVector::VectorPlaneProject(state->GetVelocity_WorldSpace(),normal).GetClampedToMaxSize(maxSpeed);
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

    const double clearance=radius+FMath::Clamp(static_cast<double>(SurfaceSkin),0.5,20.0);
    const double reach=FMath::Clamp(static_cast<double>(SurfaceProbeReach),5.0,300.0);
    const double minTurnDot=FMath::Cos(FMath::DegreesToRadians(FMath::Clamp(static_cast<double>(MaxSurfaceTurnAngle),1.0,120.0)));
    const double maxSlice=FMath::Clamp(static_cast<double>(MaxSubstepDistance),1.0,50.0);
    FSurfaceQuery query(*updated->GetWorld(),*primitive,SurfaceTraceChannel,bIsStaticSurfaceOnly);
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
        if (query.CanOrient(updated->GetComponentLocation(),target,shape)==false) return false;
        if (Move(FVector::ZeroVector,target)==false) return false;
        // The component, rather than a requested orientation, is authoritative.
        return FVector::DotProduct(updated->GetComponentQuat().GetAxisZ(),newNormal)>0.999;
    };
    // Just past a convex corner the capsule center can be one radius
    // outside the new face. Its leading extent is still over that face.
    // Accept that nearby plane only at the committed offset, never a gap
    // with a different height or orientation.
    auto NearSupport = [&](const FVector& center,const FVector& up,const FVector& tangent,FHitResult& hit)
    {
        const double inset=FMath::Clamp(clearance*0.2,3.0,15.0);
        if (query.Support(center+tangent*(clearance+inset),up,clearance,reach,hit)==false) return false;
        return FVector::DotProduct(hit.ImpactNormal,up)>0.98
            && FMath::Abs(FVector::DotProduct(center-hit.ImpactPoint,up)-clearance)
                <=FMath::Max(0.5,static_cast<double>(SurfaceSkin));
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

    // At rest still maintain contact. No locomotion occurs in this branch.
    FHitResult support;
    bool bSupported=query.Support(updated->GetComponentLocation(),normal,clearance,reach,support);
    if (bSupported==false)
        bSupported=NearSupport(updated->GetComponentLocation(),normal,heading,support);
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
        if (bSupported==false) bSupported=NearSupport(position,normal,heading,support);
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
                && cornerDistance>=-SurfaceTolerance*4.0)
            {
                bCandidate=true;bInner=true;candidate=forwardHit;
            }
        }

        const bool bNextSupport=query.Support(position+heading*slice,normal,clearance,reach,nextSupport);
        FHitResult bridgeSupport;
        const bool bBridgeSupport=bNextSupport==false && NearSupport(position+heading*slice,normal,heading,bridgeSupport);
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
            const double distance=FMath::Clamp(cornerDistance,0.0,slice);
            if (Step(distance)==false) { bBlocked=true;break; }
            const FVector newNormal=candidate.ImpactNormal.GetSafeNormal();
            const FVector newHeading=TransportTangent(heading,normal,newNormal);
            // Verify the new face at the committed corner before rotating.
            // The old/new offset planes are both outside the bounding sphere.
            FHitResult confirmed;
            const FVector center=updated->GetComponentLocation();
            const bool bNewDirect=query.Support(center+newHeading*FMath::Min(maxSlice,2.0),newNormal,clearance,reach,confirmed);
            const bool bNewConfirmed=bNewDirect || NearSupport(center,newNormal,newHeading,confirmed);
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
            bDetach=bSupported==false;
            break;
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

    // Recreate velocity from committed traveled distance in the FINAL
    // tangent. Contact correction and rotation are not forward drive.
    const FVector velocity=heading*(movedDistance/dt);
    output.SetTransforms_WorldSpace(updated->GetComponentLocation(),updated->GetComponentRotation(),
        velocity,FVector::ZeroVector,nullptr,NAME_None);
    output.MoveDirectionIntent=params.ProposedMove.bHasDirIntent
        ? heading*FMath::Clamp(params.ProposedMove.DirectionIntent.Size(),0.0,1.0) : FVector::ZeroVector;
    if (bDetach==true && UnsupportedMovementMode.IsNone()==false)
    {
        outputState.MovementEndState.NextModeName=UnsupportedMovementMode;
        outputState.MovementEndState.RemainingMs=0.f;
    }
}
