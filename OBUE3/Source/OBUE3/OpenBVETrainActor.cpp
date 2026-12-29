
#include "OpenBVETrainActor.h"
#include "OpenBVEIpcActor.h"

#include "Math/RotationMatrix.h"

#include "Components/SceneComponent.h"
#include "Components/StaticMeshComponent.h"

#include "UObject/ConstructorHelpers.h"
#include "Components/SpotLightComponent.h"


AOpenBVETrainActor::AOpenBVETrainActor()
{
    PrimaryActorTick.bCanEverTick = true;

    // Create root component.
    USceneComponent* SceneRoot =
        CreateDefaultSubobject<USceneComponent>(
            TEXT("SceneRoot")
        );

    SetRootComponent(SceneRoot);


    // Load train body mesh.
    static ConstructorHelpers::FObjectFinder<UStaticMesh>
        TrainBodyMeshAsset(
            TEXT("/Game/Train/Materials/Body.Body")
        );

    if (TrainBodyMeshAsset.Succeeded())
    {
        TrainBodyMesh = TrainBodyMeshAsset.Object;
    }
    else
    {
        UE_LOG(
            LogTemp,
            Error,
            TEXT("[OpenBVE] Failed to load train body mesh.")
        );
    }


    // Load bogie mesh.
    static ConstructorHelpers::FObjectFinder<UStaticMesh>
        BogieMeshAsset(
            TEXT("/Game/Train/Materials/Bogie.Bogie")
        );

    if (BogieMeshAsset.Succeeded())
    {
        BogieMesh = BogieMeshAsset.Object;
    }
    else
    {
        UE_LOG(
            LogTemp,
            Error,
            TEXT("[OpenBVE] Failed to load bogie mesh.")
        );
    }


    // Load wheel mesh.
    static ConstructorHelpers::FObjectFinder<UStaticMesh>
        WheelMeshAsset(
            TEXT("/Game/Train/Materials/Wheel.Wheel")
        );

    if (WheelMeshAsset.Succeeded())
    {
        WheelMesh = WheelMeshAsset.Object;
    }
    else
    {
        UE_LOG(
            LogTemp,
            Error,
            TEXT("[OpenBVE] Failed to load wheel mesh.")
        );
    }
}


void AOpenBVETrainActor::CreateCarMeshes(int32 RequiredCount)
{
    while (CarMeshes.Num() < RequiredCount)
    {
        const int32 CarIndex = CarMeshes.Num();


        // --------------------------------------------------
        // Create car body
        // --------------------------------------------------

        UStaticMeshComponent* CarMesh =
            NewObject<UStaticMeshComponent>(
                this,
                *FString::Printf(
                    TEXT("OpenBVECar_%d"),
                    CarIndex
                )
            );

        if (!CarMesh)
        {
            break;
        }

        CarMesh->SetStaticMesh(TrainBodyMesh);

        CarMesh->SetMobility(EComponentMobility::Movable);

        CarMesh->SetCollisionEnabled(
            ECollisionEnabled::NoCollision
        );

        CarMesh->SetRelativeScale3D(FVector(1.0));

        CarMesh->SetupAttachment(RootComponent);

        CarMesh->RegisterComponent();

        CarMeshes.Add(CarMesh);


        // --------------------------------------------------
        // Create two bogies
        // --------------------------------------------------

        const double BogiePositions[2] =
        {
            815.0,
            -815.0
        };

        for (int32 BogieIndex = 0;
            BogieIndex < 2;
            BogieIndex++)
        {
            UStaticMeshComponent* BogieComponent =
                NewObject<UStaticMeshComponent>(
                    this,
                    *FString::Printf(
                        TEXT("OpenBVEBogie_%d_%d"),
                        CarIndex,
                        BogieIndex
                    )
                );

            if (!BogieComponent)
            {
                continue;
            }

            BogieComponent->SetStaticMesh(BogieMesh);

            BogieComponent->SetMobility(
                EComponentMobility::Movable
            );

            BogieComponent->SetCollisionEnabled(
                ECollisionEnabled::NoCollision
            );

            BogieComponent->SetRelativeScale3D(
                FVector(1.0)
            );

            BogieComponent->SetupAttachment(CarMesh);

            BogieComponent->SetRelativeLocation(
                FVector(
                    BogiePositions[BogieIndex],
                    0.0,
                    0.0
                )
            );

            BogieComponent->RegisterComponent();

            BogieMeshes.Add(BogieComponent);
            UE_LOG(
                LogTemp,
                Warning,
                TEXT("[OpenBVE] Bogie component %s | Mesh: %s | Registered: %d"),
                *BogieComponent->GetName(),
                BogieComponent->GetStaticMesh()
                ? *BogieComponent->GetStaticMesh()->GetName()
                : TEXT("NULL"),
                BogieComponent->IsRegistered()
            );
        }


        // --------------------------------------------------
        // Create four wheels
        // --------------------------------------------------

        const FVector WheelPositions[4] =
        {
            FVector(939.0, 0.0, 40.0),
            FVector(695.0, 0.0, 40.0),
            FVector(-695.0, 0.0, 40.0),
            FVector(-939.0, 0.0, 40.0)
        };

        for (int32 WheelIndex = 0;
            WheelIndex < 4;
            WheelIndex++)
        {
            UStaticMeshComponent* WheelComponent =
                NewObject<UStaticMeshComponent>(
                    this,
                    *FString::Printf(
                        TEXT("OpenBVEWheel_%d_%d"),
                        CarIndex,
                        WheelIndex
                    )
                );

            if (!WheelComponent)
            {
                continue;
            }

            WheelComponent->SetStaticMesh(WheelMesh);

            WheelComponent->SetMobility(
                EComponentMobility::Movable
            );

            WheelComponent->SetCollisionEnabled(
                ECollisionEnabled::NoCollision
            );

            WheelComponent->SetRelativeScale3D(
                FVector(1.0)
            );

            WheelComponent->SetupAttachment(CarMesh);

            WheelComponent->SetRelativeLocation(
                WheelPositions[WheelIndex]
            );

            WheelComponent->RegisterComponent();

            WheelMeshes.Add(WheelComponent);
            UE_LOG(
                LogTemp,
                Warning,
                TEXT("[OpenBVE] Wheel component %s | Mesh: %s | Registered: %d"),
                *WheelComponent->GetName(),
                WheelComponent->GetStaticMesh()
                ? *WheelComponent->GetStaticMesh()->GetName()
                : TEXT("NULL"),
                WheelComponent->IsRegistered()
            );
        }


        UE_LOG(
            LogTemp,
            Display,
            TEXT("[OpenBVE] Created car %d with 2 bogies and 4 wheels."),
            CarIndex
        );
    }
}


void AOpenBVETrainActor::UpdateCarMeshes()
{
    if (!IpcActor)
    {
        return;
    }

    const int32 CarCount = IpcActor->Cars.Num();

    CreateCarMeshes(CarCount);

    for (int32 i = 0;
        i < CarCount && i < CarMeshes.Num();
        i++)
    {
        const FOpenBVECarState& Car = IpcActor->Cars[i];


        // Convert OpenBVE position to Unreal coordinates.
        FVector UnrealPosition(
            Car.WorldZ * 100.0,
            Car.WorldX * 100.0,
            Car.WorldY * 100.0
        );


        // Convert forward direction.
        FVector UnrealForward(
            Car.DirectionZ,
            Car.DirectionX,
            Car.DirectionY
        );


        // Convert up direction.
        FVector UnrealUp(
            Car.UpZ,
            Car.UpX,
            Car.UpY
        );


        if (UnrealForward.IsNearlyZero() ||
            UnrealUp.IsNearlyZero())
        {
            continue;
        }

        UnrealForward.Normalize();
        UnrealUp.Normalize();


        FRotator UnrealRotation =
            FRotationMatrix::MakeFromXZ(
                UnrealForward,
                UnrealUp
            ).Rotator();


        // Update the car body.
        // Bogies and wheels follow automatically
        // because they are attached to this component.

        CarMeshes[i]->SetWorldLocationAndRotation(
            UnrealPosition,
            UnrealRotation
        );
    }
}


void AOpenBVETrainActor::UpdateHeadlights()
{
    if (!IpcActor)
    {
        return;
    }

    TSet<int32> ActiveHeadlightIds;

    for (const FOpenBVEHeadlightState& Headlight : IpcActor->Headlights)
    {
        const int32 Id = Headlight.Id;
        const int32 CarIndex = Headlight.CarIndex;

        if (!CarMeshes.IsValidIndex(CarIndex) ||
            !IsValid(CarMeshes[CarIndex]))
        {
            continue;
        }

        ActiveHeadlightIds.Add(Id);

        USpotLightComponent* Light = nullptr;

        if (TObjectPtr<USpotLightComponent>* Existing =
            HeadlightComponents.Find(Id))
        {
            Light = Existing->Get();
        }

        if (!IsValid(Light))
        {
            Light = NewObject<USpotLightComponent>(
                this,
                *FString::Printf(TEXT("OpenBVEHeadlight_%d"), Id)
            );

            if (!Light)
            {
                continue;
            }

            Light->SetMobility(EComponentMobility::Movable);
            Light->SetupAttachment(CarMeshes[CarIndex]);
            Light->RegisterComponent();

            HeadlightComponents.Add(Id, Light);
        }
        else if (Light->GetAttachParent() != CarMeshes[CarIndex])
        {
            Light->AttachToComponent(
                CarMeshes[CarIndex],
                FAttachmentTransformRules::KeepRelativeTransform
            );
        }

        // OpenBVE (X,Y,Z) -> Unreal (Z,X,Y), metres -> centimetres.
        Light->SetRelativeLocation(
            FVector(
                Headlight.Z * 100.0,
                Headlight.X * 100.0,
                Headlight.Y * 100.0
            )
        );

        // OpenBVE pitch and planar rotation, in degrees.
        Light->SetRelativeRotation(
            FRotator(
                Headlight.Pitch,
                Headlight.PlanarRotation,
                0.0
            )
        );

        Light->SetLightColor(
            FLinearColor(
                Headlight.Red / 255.0f,
                Headlight.Green / 255.0f,
                Headlight.Blue / 255.0f
            )
        );

        Light->SetIntensityUnits(ELightUnits::Candelas);

        // The evaluated function controls the brightness.
        // Values greater than 1 are allowed to scale brightness.
        const double EffectiveBrightness =
            Headlight.Brightness * FMath::Max(0.0, Headlight.Value);

        Light->SetIntensity(EffectiveBrightness);

        Light->SetOuterConeAngle(
            FMath::Clamp(Headlight.ConeAngle, 0.0, 90.0)
        );

        Light->SetAttenuationRadius(
            Headlight.AttenuationRadius * 100.0
        );

        Light->SetVisibility(EffectiveBrightness > 0.0);
    }

    // Disable components whose definitions are no longer present.
    for (auto& Pair : HeadlightComponents)
    {
        if (!ActiveHeadlightIds.Contains(Pair.Key) &&
            IsValid(Pair.Value))
        {
            Pair.Value->SetVisibility(false);
            Pair.Value->SetIntensity(0.0);
        }
    }
}

void AOpenBVETrainActor::BeginPlay()
{
    Super::BeginPlay();

    if (IpcActor)
    {
        AddTickPrerequisiteActor(IpcActor);
    }
}


void AOpenBVETrainActor::Tick(float DeltaTime)
{
    Super::Tick(DeltaTime);

    if (!IpcActor || !IpcActor->SimulationLoaded)
    {
        return;
    }

    LastTrackPositionMeters =
        IpcActor->TrackPositionMeters;


    // Convert OpenBVE world position.
    FVector UnrealPosition(
        IpcActor->WorldZ * 100.0,
        IpcActor->WorldX * 100.0,
        IpcActor->WorldY * 100.0
    );

    SetActorLocation(UnrealPosition);


    // Convert direction vector.
    FVector UnrealForward(
        IpcActor->DirectionZ,
        IpcActor->DirectionX,
        IpcActor->DirectionY
    );


    // Convert up vector.
    FVector UnrealUp(
        IpcActor->UpZ,
        IpcActor->UpX,
        IpcActor->UpY
    );


    if (!UnrealForward.IsNearlyZero() &&
        !UnrealUp.IsNearlyZero())
    {
        UnrealForward.Normalize();
        UnrealUp.Normalize();

        FRotator NewRotation =
            FRotationMatrix::MakeFromXZ(
                UnrealForward,
                UnrealUp
            ).Rotator();

        SetActorRotation(NewRotation);
    }


    UpdateCarMeshes();
    UpdateHeadlights();


    // --------------------------------------------------
    // Animate wheels
    // --------------------------------------------------

    // OpenBVE formula:
    // rotation = rotation + delta * speedometer / 0.40
    //
    // Speed is in metres per second.
    // Wheel radius is 0.40 metres.
    // Rotation is accumulated in radians.

    const double WheelRadiusMeters = 0.40;

    WheelRotationRadians -=
        static_cast<double>(DeltaTime) *
        static_cast<double>(IpcActor->SpeedMetersPerSecond) /
        WheelRadiusMeters;


    // Keep the accumulated angle within one revolution.
    WheelRotationRadians = FMath::Fmod(
        WheelRotationRadians,
        2.0 * PI
    );


    // Unreal rotations use degrees.
    const float WheelAngleDegrees =
        FMath::RadiansToDegrees(WheelRotationRadians);


    // Apply rotation to every wheel.
    for (UStaticMeshComponent* WheelComponent : WheelMeshes)
    {
        if (!IsValid(WheelComponent))
        {
            continue;
        }

        // Pitch rotates around the local Y axis.
        // This is the wheel axle.
        WheelComponent->SetRelativeRotation(
            FRotator(
                WheelAngleDegrees,
                0.0,
                0.0
            )
        );
    }
}
