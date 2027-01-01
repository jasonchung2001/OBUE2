#pragma once

#include "CoreMinimal.h"
#include "GameFramework/Actor.h"
#include "OpenBVEIpcActor.generated.h"

class FRunnableThread;
class FOpenBVEIpcWorker;

USTRUCT(BlueprintType)
struct FOpenBVECarState
{
    GENERATED_BODY()

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Cars")
    int32 Index = 0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Cars")
    double TrackPosition = 0.0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Cars")
    double WorldX = 0.0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Cars")
    double WorldY = 0.0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Cars")
    double WorldZ = 0.0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Cars")
    double DirectionX = 0.0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Cars")
    double DirectionY = 0.0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Cars")
    double DirectionZ = 0.0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Cars")
    double UpX = 0.0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Cars")
    double UpY = 0.0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Cars")
    double UpZ = 0.0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Cars")
    double SideX = 0.0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Cars")
    double SideY = 0.0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Cars")
    double SideZ = 0.0;
};

USTRUCT(BlueprintType)
struct FOpenBVEHeadlightState
{
    GENERATED_BODY()

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Headlights")
    int32 Id = 0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Headlights")
    int32 CarIndex = 0;

    // OpenBVE coordinates, in metres.
    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Headlights")
    double X = 0.0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Headlights")
    double Y = 0.0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Headlights")
    double Z = 0.0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Headlights")
    double Pitch = 0.0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Headlights")
    double PlanarRotation = 0.0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Headlights")
    int32 Red = 255;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Headlights")
    int32 Green = 255;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Headlights")
    int32 Blue = 255;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Headlights")
    double Brightness = 0.0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Headlights")
    double ConeAngle = 0.0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Headlights")
    double AttenuationRadius = 0.0;

    // Current evaluated value of the OpenBVE Function expression.
    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Headlights")
    double Value = 0.0;
};

USTRUCT(BlueprintType)
struct FOpenBVECameraState
{
    GENERATED_BODY()

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Camera")
    double X = 0.0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Camera")
    double Y = 0.0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Camera")
    double Z = 0.0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Camera")
    double DirectionX = 0.0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Camera")
    double DirectionY = 0.0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Camera")
    double DirectionZ = 0.0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Camera")
    double UpX = 0.0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Camera")
    double UpY = 0.0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Camera")
    double UpZ = 0.0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Camera")
    double SideX = 0.0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Camera")
    double SideY = 0.0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Camera")
    double SideZ = 0.0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Camera")
    double VerticalViewingAngle = 0.0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Camera")
    double HorizontalViewingAngle = 0.0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Camera")
    bool bIsInterior = false;

    // True only when the IPC payload actually contains a valid isInterior field.
    // Camera transform validity and camera-mode validity are tracked separately.
    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Camera")
    bool bInteriorModeValid = false;
};

UCLASS()
class OBUE3_API AOpenBVEIpcActor : public AActor
{
    GENERATED_BODY()

public:

    AOpenBVEIpcActor();

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE")
    bool SimulationLoaded = false;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE")
    float SpeedMetersPerSecond = 0.0f;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE")
    float TrackPositionMeters = 0.0f;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE")
    int32 PowerNotch = 0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE")
    int32 BrakeNotch = 0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE")
    int32 Reverser = 0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE")
    int32 Sequence = 0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE")
    FString SimulationStatus;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE")
    int32 TrackIndex = 0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Position")
    double WorldX = 0.0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Position")
    double WorldY = 0.0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Position")
    double WorldZ = 0.0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Position")
    double DirectionX = 0.0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Position")
    double DirectionY = 0.0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Position")
    double DirectionZ = 0.0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Position")
    double UpX = 0.0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Position")
    double UpY = 0.0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Position")
    double UpZ = 0.0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Cars")
    TArray<FOpenBVECarState> Cars;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Headlights")
    TArray<FOpenBVEHeadlightState> Headlights;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Camera")
    FOpenBVECameraState CameraState;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Camera")
    bool CameraStateValid = false;

    // Shared immutable snapshot buffers avoid copying very large JSON strings between
    // the IPC worker, actor, importer, and background parser.
    TSharedPtr<FString, ESPMode::ThreadSafe> StaticObjectSnapshotJson;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Objects")
    bool StaticObjectSnapshotReceived = false;
    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Objects")
    int32 StaticObjectSnapshotRevision = 0;

    TSharedPtr<FString, ESPMode::ThreadSafe> TrainObjectSnapshotJson;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Objects")
    bool TrainObjectSnapshotReceived = false;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Objects")
    int32 TrainObjectSnapshotRevision = 0;

    TSharedPtr<FString, ESPMode::ThreadSafe> DynamicObjectSnapshotJson;
    TSharedPtr<FString, ESPMode::ThreadSafe> LatestDynamicObjectSnapshotJson;
    TSharedPtr<FString, ESPMode::ThreadSafe> LatestTFOObjectSnapshotJson;

    TSharedPtr<FString, ESPMode::ThreadSafe> CabObjectSnapshotJson;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Objects")
    bool DynamicObjectSnapshotReceived = false;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Objects")
    int32 DynamicObjectSnapshotRevision = 0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Objects")
    bool CabObjectSnapshotReceived = false;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Objects")
    int32 CabObjectSnapshotRevision = 0;
    // Send desired handle positions to OpenBVE.

    UFUNCTION(BlueprintCallable, Category = "OpenBVE|Controls")
    void SetTrainHandles(
        int32 NewPowerNotch,
        int32 NewBrakeNotch,
        int32 NewReverser
    );

    UFUNCTION(BlueprintCallable, Category = "OpenBVE|Textures")
    void RequestTexture(
        const FString& TextureId,
        bool bIncludePixels = false);

    bool DequeueTextureResponse(FString& OutResponse);

    // True while texture requests are still waiting to be sent.
    bool HasQueuedTextureRequests() const;

    // Raw car states of other trains, oldest first.
    bool DequeueOtherTrainStates(FString& OutResponse);
    void PublishMergedDynamicAndTFOSnapshot(bool bNewDynamic, bool bNewTFO);

    // Called by the importer only after the handed-off snapshot revision is fully processed.
    void NotifySnapshotImportComplete(
        bool bTrainSnapshot,
        bool bDynamicSnapshot = false,
        bool bCabSnapshot = false);

    // Car-state polling remains disabled until the initial scenery/train
    // snapshots have completed their Unreal-side import.
    void SetInitialSnapshotLoadingComplete(bool bComplete);

protected:

    virtual void BeginPlay() override;

    virtual void Tick(float DeltaTime) override;

    virtual void EndPlay(
        const EEndPlayReason::Type EndPlayReason
    ) override;

private:

    bool bPendingDynamicMerge = false;
    bool bPendingTFOMerge = false;
    bool bPublishedSnapshotIncludesTFO = false;

    FOpenBVEIpcWorker* Worker = nullptr;

    FRunnableThread* WorkerThread = nullptr;

    void StartWorker();

    void StopWorker();

    bool ParseStateResponse(const FString& ResponseText);


};