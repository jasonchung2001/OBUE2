#pragma once

#include "CoreMinimal.h"
#include "GameFramework/Actor.h"
#include "Containers/Queue.h"
#include "HAL/ThreadSafeCounter.h"
#include "RenderCommandFence.h"
#include "OpenBVEObjectImporter.generated.h"

class AOpenBVEIpcActor;
class AOpenBVECameraActor;
class AOpenBVETrainActor;
class ASkyLight;
class UProceduralMeshComponent;
class UInstancedStaticMeshComponent;
class UStaticMesh;
class UMaterialInterface;
class UMaterialInstanceDynamic;
class FJsonObject;


// Reflected key type because it is used by a UPROPERTY TMap.
USTRUCT()
struct FDynamicInstanceGroupKey
{
    GENERATED_BODY()

    UPROPERTY()
    int32 MeshId = INDEX_NONE;

    UPROPERTY()
    int32 CarIndex = INDEX_NONE;

    bool operator==(const FDynamicInstanceGroupKey& Other) const
    {
        return MeshId == Other.MeshId && CarIndex == Other.CarIndex;
    }

    friend uint32 GetTypeHash(const FDynamicInstanceGroupKey& Key)
    {
        return HashCombine(GetTypeHash(Key.MeshId), GetTypeHash(Key.CarIndex));
    }
};

/**
 * Imports OpenBVE scenery and train geometry, and batches dynamic train objects
 * into instanced static-mesh components grouped by source mesh and car anchor.
 */
UCLASS()
class OBUE3_API AOpenBVEObjectImporter : public AActor
{
    GENERATED_BODY()

public:
    AOpenBVEObjectImporter();

    virtual void Tick(float DeltaTime) override;

    UPROPERTY(EditInstanceOnly, BlueprintReadWrite, Category = "OpenBVE|Objects")
    TObjectPtr<AOpenBVEIpcActor> IpcActor = nullptr;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "OpenBVE|Objects")
    double OpenBVEUnitsToCentimeters = 100.0;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "OpenBVE|Objects")
    bool bInvertOpenBVEHorizontalAxis = true;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "OpenBVE|Objects")
    bool bReverseTriangleWinding = true;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "OpenBVE|Objects")
    bool bImportAutomatically = true;

    UFUNCTION(BlueprintCallable, Category = "OpenBVE|Objects")
    void ImportSnapshot();

    UFUNCTION(BlueprintCallable, Category = "OpenBVE|Objects")
    void ClearImportedObjects();

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Objects")
    int32 ImportedInstanceCount = 0;

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category = "OpenBVE|Objects")
    int32 ImportedMeshCount = 0;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "OpenBVE|Materials")
    TObjectPtr<UMaterialInterface> TexturedMaterialTemplate = nullptr;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "OpenBVE|Materials")
    TObjectPtr<UMaterialInterface> AdditiveMaterialTemplate = nullptr;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "OpenBVE|Materials")
    TObjectPtr<UMaterialInterface> TranslucentMaterialTemplate = nullptr;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "OpenBVE|Materials")
    TObjectPtr<UMaterialInterface> MaskedDitherMaterialTemplate = nullptr;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "OpenBVE|Materials")
    TObjectPtr<UMaterialInterface> UnlitMaterialTemplate = nullptr;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "OpenBVE|Materials")
    TObjectPtr<UMaterialInterface> TranslucentUnlitMaterialTemplate = nullptr;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "OpenBVE|Materials")
    TObjectPtr<UMaterialInterface> MaskedUnlitMaterialTemplate = nullptr;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "OpenBVE|Materials")
    FName TextureParameterName = TEXT("OpenBVETexture");

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "OpenBVE|Materials")
    FName NightTextureParameterName = TEXT("OpenBVENightTexture");

    UPROPERTY(EditAnywhere, Category = "OpenBVE|Background",
        meta = (ClampMin = "0.1", ClampMax = "3.0"))
    float BackgroundBrightnessExponent = 0.4f;

    // Allows daytime backgrounds to exceed their original texture brightness
    // without changing the minimum brightness used at night.
    UPROPERTY(EditAnywhere, Category = "OpenBVE|Background",
        meta = (ClampMin = "1.0", ClampMax = "20.0"))
    float BackgroundBrightnessMultiplier = 10.0f;

protected:
    virtual void BeginPlay() override;

private:
    bool bHasImportedSnapshot = false;
    int32 LastProcessedSnapshotRevision = INDEX_NONE;
    int32 LastProcessedTrainSnapshotRevision = INDEX_NONE;
    int32 LastProcessedDynamicSnapshotRevision = INDEX_NONE;
    int32 LastProcessedCabSnapshotRevision = INDEX_NONE;

    // Revision guards and rate limiter used by the early environment/brightness
    // application and snapshot texture-wait diagnostics in OpenBVEObjectImporter.cpp.
    int32 LastEnvironmentAppliedSceneryRevision = INDEX_NONE;
    int32 LastRouteBrightnessAppliedTrainRevision = INDEX_NONE;
    double LastSnapshotWaitDiagnosticSeconds = 0.0;
    // Sequential snapshot processing.
    bool bSnapshotProcessingActive = false;
    bool bActiveSnapshotIsTrain = false;
    bool bActiveSnapshotIsDynamic = false;
    bool bActiveSnapshotIsCab = false;
    int32 ActiveSnapshotRevision = INDEX_NONE;
    TSharedPtr<FString, ESPMode::ThreadSafe> ActiveSnapshotJson;

    // Snapshot JSON is deserialized on a worker thread. Only the game-thread
    // completion callback updates the parsed-root caches below.
    bool bSnapshotJsonParseInProgress = false;
    bool bPendingJsonParseIsTrain = false;
    bool bPendingJsonParseIsDynamic = false;
    bool bPendingJsonParseIsCab = false;
    int32 PendingJsonParseRevision = INDEX_NONE;
    int32 CachedSnapshotJsonLength = 0;

    // Cached parsed snapshots, retained while textures are loading.
    TSharedPtr<FJsonObject> CachedSceneryRoot;
    TSharedPtr<FJsonObject> CachedTrainRoot;
    TSharedPtr<FJsonObject> CachedDynamicRoot;
    TSharedPtr<FJsonObject> CachedCabRoot;
    TMap<int32, TSharedPtr<FJsonObject>> CachedMeshDefinitions;
    // Avoid repeating the same missing-definition warning on every dynamic snapshot.
    TSet<int32> LoggedMissingMeshIds;
    FString CachedSessionId;

    // Reuse required-texture discovery while a snapshot waits for texture decoding.
    bool bPreparedTextureWaitCacheValid = false;
    bool bPreparedTextureWaitIsTrain = false;
    bool bPreparedTextureWaitIsDynamic = false;
    bool bPreparedTextureWaitIsCab = false;
    int32 PreparedTextureWaitRevision = INDEX_NONE;
    TSet<FString> PreparedRequiredTextureIds;

    // Initial train-state polling stays paused until every required train
    // texture has a valid Unreal texture resource and its pending bindings applied.
    bool bInitialTrainSnapshotImported = false;
    TSet<FString> InitialTrainRequiredTextureIds;

    int32 CachedSceneryRevision = INDEX_NONE;
    int32 CachedTrainRevision = INDEX_NONE;
    int32 CachedDynamicRevision = INDEX_NONE;
    int32 CachedCabRevision = INDEX_NONE;

    

    void ImportTrainSnapshot();

    void ImportSnapshotFromJson(
        TSharedPtr<FString, ESPMode::ThreadSafe>& SnapshotJson,
        bool bTrainSnapshot,
        int32 SnapshotRevision,
        bool bDynamicSnapshot = false,
        bool bCabSnapshot = false);

    void ResetImportedSession(const FString& NewSessionId);

    struct FOpenBVETexturePixels
    {
        int32 Width = 0;
        int32 Height = 0;
        FString TexturePath;

        TArray<uint8> RGBA;
        bool bHasTransparency = false;

        int32 CurrentFrame = 0;
        int32 TotalFrames = 1;
        double FrameInterval = 0.0;
        int32 TransparentPixelCount = 0;
        int32 SemiTransparentPixelCount = 0;
        int32 OpaquePixelCount = 0;
        double DecodeMs = 0.0;
        double FileReadMs = 0.0;
        double ImageDecodeMs = 0.0;
        double Base64DecodeMs = 0.0;
        double AlphaScanMs = 0.0;
        int64 SourceFileBytes = 0;
        bool bNeedsFallback = false;
        bool bDecodeFailed = false;
    };

    using FOpenBVETextureDecodeResult = TPair<FString, FOpenBVETexturePixels>;
    using FOpenBVETextureDecodeQueue = TQueue<
        TSharedPtr<FOpenBVETextureDecodeResult, ESPMode::ThreadSafe>, EQueueMode::Mpsc>;

    // Response backlog and decode state are owned by the game thread.
    TQueue<FString, EQueueMode::Spsc> PendingTextureResponseQueue;
    TSharedPtr<FOpenBVETextureDecodeQueue, ESPMode::ThreadSafe> CompletedTextureDecodeQueue;
    TSet<FString> PendingTextureDecodeIds;
    int32 ActiveTextureDecodeJobs = 0;
    TSharedPtr<FThreadSafeCounter, ESPMode::ThreadSafe> CompletedTextureResultsPending;

    // Rolling texture pipeline telemetry (game-thread owned).
    double LastTexturePipelineTelemetryTime = 0.0;
    int64 TextureDecodeCompletionsTotal = 0;
    int64 TexturesCreatedTotal = 0;
    double TextureDecodeMsMax = 0.0;
    double TextureCreateMsMax = 0.0;
    int32 TextureDecodeCompletionsSinceTelemetry = 0;
    int32 TexturesCreatedSinceTelemetry = 0;
    int64 TextureBytesCreatedSinceTelemetry = 0;
    double TextureDecodeMsSinceTelemetry = 0.0;
    double TextureCreateMsSinceTelemetry = 0.0;

    TMap<FString, FOpenBVETexturePixels> DecodedTextures;

    // Unreal textures created from the decoded OpenBVE RGBA data.
    UPROPERTY(Transient)
    TMap<FString, TObjectPtr<UTexture2D>> CreatedTextures;

    // UObject validity precedes render-thread resource initialization.
    TMap<FString, TSharedPtr<FRenderCommandFence>> TextureResourceFences;
    bool IsTextureResourceReady(const FString& TextureId) const;

    UTexture2D* CreateTextureFromPixels(
        const FString& TextureId,
        const FOpenBVETexturePixels& Pixels);

    // Texture request lifecycle: requests are retried if no response arrives,
    // and permanently failed IDs are allowed to import without their texture.
    TMap<FString, double> TextureRequestLastSentSeconds;
    // Retry transient UTexture2D creation failures from already-decoded pixel data.
    TMap<FString, double> TextureCreateRetryLastAttemptSeconds;
    TMap<FString, int32> TextureRequestAttempts;
    TSet<FString> TextureRequestsRequirePixels;
    TSet<FString> FallbackTextureRequestedIds;
    TSet<FString> FailedTextureIds;
    static constexpr double TextureRequestTimeoutSeconds = 2.0;
    static constexpr int32 MaxTextureRequestAttempts = 3;

    // Background texture retries continue indefinitely at a 2-second interval.
    FString PendingBackgroundTextureId;
    double LastBackgroundTextureRetrySeconds = 0.0;

    void RequestTextureWithRecovery(
        const FString& TextureId,
        bool bIncludePixels = false);

    bool ParseTextureResponse(const FString& ResponseText);

    // Scenery objects
    UPROPERTY(Transient)
    TArray<TObjectPtr<UProceduralMeshComponent>> ImportedComponents;

    TMap<int32, TObjectPtr<UProceduralMeshComponent>> ImportedComponentsByInstanceId;

    
    // Train objects
    UPROPERTY(Transient)
    TArray<TObjectPtr<UProceduralMeshComponent>> ImportedTrainComponents;

    // Train interior objects
    UPROPERTY(Transient)
    TArray<TObjectPtr<UProceduralMeshComponent>> ImportedTrainInteriorComponents;

    // The train actor whose transform owns the cab's train-local placement.
    UPROPERTY(Transient)
    TObjectPtr<AOpenBVETrainActor> TrainActor = nullptr;

    // Active OpenBVE camera, used only for interior visibility/state handling.
    UPROPERTY(Transient)
    TObjectPtr<AOpenBVECameraActor> InteriorCameraActor = nullptr;
    bool bInteriorCameraTickPrerequisiteAdded = false;

    TMap<int32, TObjectPtr<UProceduralMeshComponent>> ImportedTrainComponentsByInstanceId;

    // Runtime animated scenery is tracked independently from static scenery and trains.
    UPROPERTY(Transient)
    TArray<TObjectPtr<UProceduralMeshComponent>> ImportedDynamicComponents;
    TMap<int32, TObjectPtr<UProceduralMeshComponent>> ImportedDynamicComponentsByInstanceId;
    TMap<int32, int32> DynamicInstanceMeshIds;
    TMap<int32, int32> TrainInstanceMeshIds;

    struct FDynamicInstanceLocation
    {
        FDynamicInstanceGroupKey Group;
        int32 InstanceIndex = INDEX_NONE;
    };

    UPROPERTY(Transient)
    TMap<int32, TObjectPtr<UStaticMesh>> DynamicStaticMeshesById;

    // Mesh IDs whose source geometry cannot produce a runtime static mesh.
    // Cache failures so unchanged dynamic snapshots do not rebuild them every tick.
    TSet<int32> FailedDynamicStaticMeshIds;

    UPROPERTY(Transient)
    TMap<FDynamicInstanceGroupKey, TObjectPtr<UInstancedStaticMeshComponent>> DynamicInstanceGroups;

    TMap<int32, FDynamicInstanceLocation> DynamicInstanceLocations;

    // One moving anchor per car; that car's parts are attached to it.
    UPROPERTY(Transient)
    TMap<int32, TObjectPtr<USceneComponent>> CarAnchors;

    bool IsCarAnchor(const USceneComponent* Parent) const;

    // Other trains: one anchor per car, moved by interpolating between samples.
    struct FOtherCarSample
    {
        double Time;
        FTransform Transform;
    };
    void UpdateOtherTrains(float DeltaTime);
    FTransform OtherCarTransform(const TArray<TSharedPtr<FJsonValue>>& Data, int32 First) const;

    UPROPERTY(Transient)
    TMap<int32, TObjectPtr<USceneComponent>> OtherCarAnchors;

    TMap<int32, TArray<FOtherCarSample>> OtherCarSamples;
    double OtherNewestTime = 0.0;
    double OtherPlayTime = 0.0;

    // How far behind the newest sample other trains are shown, in seconds.
    UPROPERTY(EditAnywhere, Category = "OpenBVE", meta = (ClampMin = "0.0", ClampMax = "0.5"))
    float OtherTrainDelay = 0.06f;

    // Route light and background image.
    void ApplyEnvironment(const TSharedPtr<FJsonObject>& Environment);
    void AppendBackgroundDiagnostic(const FString& Message) const;

    UPROPERTY(Transient)
    TObjectPtr<UProceduralMeshComponent> BackgroundMesh = nullptr;

    UPROPERTY(Transient)
    TObjectPtr<UMaterialInstanceDynamic> BackgroundMaterial = nullptr;

    UPROPERTY(Transient)
    TObjectPtr<class ADirectionalLight> RouteLight = nullptr;

    UPROPERTY(Transient)
    TObjectPtr<class ASkyLight> RouteAmbientLight = nullptr;
    // Optional manually assigned shadowless fill light, driven by route .Brightness.
    UPROPERTY(EditInstanceOnly, Category = "OpenBVE")
    TObjectPtr<class ADirectionalLight> RouteFillLight = nullptr;

    FString BackgroundKey;

    // Brightest the route light may be; .Brightness scales down from this.
    float RouteLightFullIntensity = -1.0f;
    float RouteBrightness = 1.0f;
    float MinimumRouteBackgroundBrightness = 0.05f;
    float CurrentRouteBackgroundBrightness = 1.0f;
    UPROPERTY(EditAnywhere, Category = "OpenBVE", meta = (ClampMin = "0.0", ClampMax = "1.0"))
    float RouteFillLightIntensityRatio = 0.05f;

    // Dimmest the sun gets at .Brightness 0.
    UPROPERTY(EditAnywhere, Category = "OpenBVE", meta = (ClampMin = "0.0", ClampMax = "1.0"))
    float MinimumRouteBrightness = 0.05f;
    // UV offset already added to each component's vertices (TextureShiftX/YFunction).
    TMap<TWeakObjectPtr<UProceduralMeshComponent>, FVector2D> AppliedTextureShift;

    FVector ConvertOpenBVEPosition(const FVector& Value) const;
    FVector ConvertOpenBVENormal(const FVector& Value) const;
    TMap<FString, TArray<UMaterialInstanceDynamic*>> PendingTextureMaterials;
    TMap<FString, TArray<UMaterialInstanceDynamic*>> PendingNightTextureMaterials;
    TMap<FString, TArray<UMaterialInstanceDynamic*>> PendingNightTextureFallbackMaterials;

    void ApplyTextureToPendingMaterials(
        const FString& TextureId,
        UTexture2D* Texture);

    void ApplyNightTextureToPendingMaterials(
        const FString& TextureId,
        UTexture2D* Texture);
};
