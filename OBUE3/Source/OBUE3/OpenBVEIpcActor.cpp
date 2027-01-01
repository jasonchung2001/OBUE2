#include "OpenBVEIpcActor.h"
#include "OpenBVEMeshStore.h"

#include "Dom/JsonObject.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"

#include "HAL/Runnable.h"
#include "HAL/RunnableThread.h"
#include "Containers/Queue.h"

#include <cstring>
#include <atomic>

#if PLATFORM_WINDOWS
#include "Windows/AllowWindowsPlatformTypes.h"
#include <Windows.h>
#include "Windows/HideWindowsPlatformTypes.h"
#endif

// ============================================================
// Background IPC worker
// ============================================================

#if PLATFORM_WINDOWS
// Response frame: payload length (4 bytes, little-endian), type (1 byte), payload.
// Reads one whole frame into OutPayload (no terminator added).
static bool ReadOpenBVEFrame(HANDLE Pipe, TArray<char>& OutPayload, double TimeoutSeconds,
    TFunctionRef<bool()> ShouldStop, bool* bOutTimedOut = nullptr)
{
    constexpr uint32 MaxPayloadBytes = 256u * 1024u * 1024u;
    const double Deadline = FPlatformTime::Seconds() + TimeoutSeconds;

    auto ReadExact = [&](char* Destination, uint32 Count)
    {
        uint32 Done = 0;
        while (Done < Count)
        {
            if (ShouldStop())
            {
                return false;
            }
            if (FPlatformTime::Seconds() >= Deadline)
            {
                if (bOutTimedOut)
                {
                    *bOutTimedOut = true;
                }
                return false;
            }
            DWORD Available = 0;
            if (!PeekNamedPipe(Pipe, nullptr, 0, nullptr, &Available, nullptr))
            {
                return false;
            }
            if (Available == 0)
            {
                // A timed sleep can last far longer than 1 ms, so only yield mid-frame.
                FPlatformProcess::Sleep(Done > 0 ? 0.0f : 0.001f);
                continue;
            }
            DWORD Read = 0;
            const DWORD Wanted = FMath::Min<DWORD>(Available, Count - Done);
            if (!ReadFile(Pipe, Destination + Done, Wanted, &Read, nullptr) || Read == 0)
            {
                return false;
            }
            Done += Read;
        }
        return true;
    };

    uint8 Header[5];
    if (!ReadExact(reinterpret_cast<char*>(Header), 5))
    {
        return false;
    }
    const uint32 Length = uint32(Header[0]) | uint32(Header[1]) << 8 |
        uint32(Header[2]) << 16 | uint32(Header[3]) << 24;
    if (Length > MaxPayloadBytes || (Header[4] != 1 /* JSON */ && Header[4] != 2 /* JSON + meshes */))
    {
        UE_LOG(LogTemp, Error, TEXT("[OpenBVE IPC] Bad frame header (length %u, type %d)."), Length, int32(Header[4]));
        return false;
    }
    OutPayload.SetNumUninitialized(static_cast<int32>(Length));
    if (Length > 0 && !ReadExact(OutPayload.GetData(), Length))
    {
        return false;
    }
    if (Header[4] == 1)
    {
        return true;
    }

    // Store the meshes, then hand on the JSON alone.
    OpenBVEMeshStore::FReader Reader(
        reinterpret_cast<const uint8*>(OutPayload.GetData()), OutPayload.Num());
    const int32 JsonLength = Reader.ReadCount(1);
    const int32 JsonStart = Reader.Offset;
    Reader.Offset += JsonLength;
    const int32 MeshCount = Reader.ReadCount(8);
    for (int32 Mesh = 0; Mesh < MeshCount && Reader.bOk; ++Mesh)
    {
        const int32 MeshId = Reader.Read<int32>();
        const int32 Size = Reader.ReadCount(1);
        if (Reader.bOk)
        {
            OpenBVEMeshStore::Put(MeshId, Reader.Data + Reader.Offset, Size);
            Reader.Offset += Size;
        }
    }
    if (!Reader.bOk)
    {
        UE_LOG(LogTemp, Error, TEXT("[OpenBVE IPC] Bad mesh section (%u bytes)."), Length);
        return false;
    }
    FMemory::Memmove(OutPayload.GetData(), OutPayload.GetData() + JsonStart, JsonLength);
    OutPayload.SetNum(JsonLength);
    return true;
}
#endif

#if PLATFORM_WINDOWS
// Repeats one request on its own pipe, so other transfers never delay it.
class FOpenBVEChannelWorker : public FRunnable
{
public:
    FOpenBVEChannelWorker(FThreadSafeBool& InStop, const wchar_t* InPipeName, const char* InRequest,
        const TCHAR* InLabel, double InPeriod, TFunction<bool()> InCanSend, TFunction<void(FString&&)> InOnResponse)
        : bStop(InStop), PipeName(InPipeName), Request(InRequest), Label(InLabel), Period(InPeriod),
          CanSend(MoveTemp(InCanSend)), OnResponse(MoveTemp(InOnResponse))
    {
    }

    virtual uint32 Run() override
    {
        HANDLE Pipe = INVALID_HANDLE_VALUE;
        double ReportStart = FPlatformTime::Seconds();
        double Slowest = 0.0;
        double LastFailureLog = 0.0;
        int32 Count = 0;

        while (!bStop)
        {
            if (!CanSend())
            {
                FPlatformProcess::Sleep(0.002f);
                continue;
            }
            if (Pipe == INVALID_HANDLE_VALUE)
            {
                Pipe = CreateFileW(PipeName,
                    GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
                if (Pipe == INVALID_HANDLE_VALUE)
                {
                    const double Now = FPlatformTime::Seconds();
                    if (FCString::Stricmp(Label, TEXT("getTFOObjectSnapshot")) == 0 &&
                        Now - LastFailureLog >= 5.0)
                    {
                        UE_LOG(LogTemp, Warning,
                            TEXT("[OpenBVE TFO IPC] Pipe connection failed | WinError=%lu"),
                            GetLastError());
                        LastFailureLog = Now;
                    }
                    FPlatformProcess::Sleep(0.5f);
                    continue;
                }
            }

            const double Start = FPlatformTime::Seconds();
            FString Response;
            if (!Exchange(Pipe, Response))
            {
                const DWORD PipeError = GetLastError();
                const double FailureNow = FPlatformTime::Seconds();
                if (FCString::Stricmp(Label, TEXT("getTFOObjectSnapshot")) == 0 &&
                    FailureNow - LastFailureLog >= 5.0)
                {
                    UE_LOG(LogTemp, Warning,
                        TEXT("[OpenBVE TFO IPC] Request/response frame failed | WinError=%lu"),
                        PipeError);
                    LastFailureLog = FailureNow;
                }
                CloseHandle(Pipe);
                Pipe = INVALID_HANDLE_VALUE;
                FPlatformProcess::Sleep(0.1f);
                continue;
            }
            if (FCString::Stricmp(Label, TEXT("getTFOObjectSnapshot")) == 0)
            {
                TSharedPtr<FJsonObject> TfoRoot;
                const TSharedRef<TJsonReader<>> TfoReader = TJsonReaderFactory<>::Create(Response);
                FString TfoType, TfoStatus, TfoMessage;
                int32 TfoInstances = -1, TfoMeshes = -1;
                if (FJsonSerializer::Deserialize(TfoReader, TfoRoot) && TfoRoot.IsValid())
                {
                    TfoRoot->TryGetStringField(TEXT("type"), TfoType);
                    TfoRoot->TryGetStringField(TEXT("status"), TfoStatus);
                    TfoRoot->TryGetStringField(TEXT("message"), TfoMessage);
                    const TSharedPtr<FJsonObject>* TfoData = nullptr;
                    if (TfoRoot->TryGetObjectField(TEXT("dynamicObjects"), TfoData) &&
                        TfoData && TfoData->IsValid())
                    {
                        const TArray<TSharedPtr<FJsonValue>>* Values = nullptr;
                        if ((*TfoData)->TryGetArrayField(TEXT("instances"), Values) && Values)
                            TfoInstances = Values->Num();
                        if ((*TfoData)->TryGetArrayField(TEXT("meshDefinitions"), Values) && Values)
                            TfoMeshes = Values->Num();
                    }
                    UE_LOG(LogTemp, Display,
                        TEXT("[OpenBVE TFO IPC] Response received | Type=%s | Status=%s | Instances=%d | Meshes=%d | Characters=%d | Message=%s"),
                        *TfoType, *TfoStatus, TfoInstances, TfoMeshes, Response.Len(), *TfoMessage);
                }
                else
                {
                    UE_LOG(LogTemp, Error,
                        TEXT("[OpenBVE TFO IPC] Invalid JSON response | Characters=%d | Prefix=%s"),
                        Response.Len(), *Response.Left(600));
                }
            }
            OnResponse(MoveTemp(Response));

            const double Now = FPlatformTime::Seconds();
            Slowest = FMath::Max(Slowest, Now - Start);
            ++Count;
            if (Now - ReportStart >= 5.0)
            {
                UE_LOG(LogTemp, Display, TEXT("[OpenBVE IPC PERF] %s | %.1f per s | slowest %.1f ms"),
                    Label, Count / (Now - ReportStart), Slowest * 1000.0);
                ReportStart = Now;
                Slowest = 0.0;
                Count = 0;
            }
            FPlatformProcess::Sleep(static_cast<float>(FMath::Max(0.001, Start + Period - FPlatformTime::Seconds())));
        }

        if (Pipe != INVALID_HANDLE_VALUE)
        {
            CloseHandle(Pipe);
        }
        return 0;
    }

private:
    bool Exchange(HANDLE Pipe, FString& OutResponse)
    {
        const DWORD Length = static_cast<DWORD>(strlen(Request));
        DWORD Written = 0;
        if (!WriteFile(Pipe, Request, Length, &Written, nullptr) || Written != Length)
        {
            return false;
        }

        TArray<char> Bytes;
        if (!ReadOpenBVEFrame(Pipe, Bytes, 15.0, [this]() { return bool(bStop); }))
        {
            return false;
        }
        Bytes.Add('\0');
        OutResponse = UTF8_TO_TCHAR(Bytes.GetData());
        return true;
    }

    FThreadSafeBool& bStop;
    const wchar_t* PipeName;
    const char* Request;
    const TCHAR* Label;
    double Period;
    TFunction<bool()> CanSend;
    TFunction<void(FString&&)> OnResponse;
};
#endif

class FOpenBVEIpcWorker : public FRunnable
{
public:
    TQueue<FString, EQueueMode::Mpsc> OtherTrainQueue;

    bool HasQueuedTextureRequests() const
    {
        return TextureRequestsQueuedCount.load(std::memory_order_relaxed) > 0;
    }

    // Set while a snapshot is waiting for the importer. Mesh definitions are
    // sent only once, so an unread snapshot must never be overwritten.
    std::atomic<bool> bStaticPending{ false };
    std::atomic<bool> bTrainPending{ false };
    std::atomic<bool> bDynamicPending{ false };
    std::atomic<bool> bTFOPending{ false };
    std::atomic<bool> bCabPending{ false };


    virtual uint32 Run() override
    {
#if PLATFORM_WINDOWS
        FOpenBVEChannelWorker StateWorker(bStopRequested,
            L"\\\\.\\pipe\\OpenBVE.Unreal.State", "{\"type\":\"getState\"}\n", TEXT("getState"), 0.008,
            [this]() { return bInitialSnapshotLoadingComplete.load(std::memory_order_acquire); },
            [this](FString&& Response) { ResponseQueue.Enqueue(MoveTemp(Response)); });
        TUniquePtr<FRunnableThread> StateThread(
            FRunnableThread::Create(&StateWorker, TEXT("OpenBVEStateWorker")));

        FOpenBVEChannelWorker DynamicWorker(bStopRequested,
            L"\\\\.\\pipe\\OpenBVE.Unreal.Dynamic", "{\"type\":\"getDynamicObjectSnapshot\"}\n",
            TEXT("getDynamicObjectSnapshot"), 1.0 / 60.0,
            [this]() { return bInitialSnapshotLoadingComplete.load(std::memory_order_acquire) && !bDynamicPending; },
            [this](FString&& Response)
            {
                // Set first: the game thread may finish importing immediately after the enqueue.
                bDynamicPending = true;
                DynamicObjectSnapshotQueue.Enqueue(
                    MakeShared<FString, ESPMode::ThreadSafe>(MoveTemp(Response)));
            });
        TUniquePtr<FRunnableThread> DynamicThread(
            FRunnableThread::Create(&DynamicWorker, TEXT("OpenBVEDynamicWorker")));

        FOpenBVEChannelWorker TFOWorker(bStopRequested,
            L"\\\\.\\pipe\\OpenBVE.Unreal.TFO", "{\"type\":\"getTFOObjectSnapshot\"}\n",
            TEXT("getTFOObjectSnapshot"), 1.0 / 60.0,
            [this]() { return bInitialSnapshotLoadingComplete.load(std::memory_order_acquire) && !bTFOPending; },
            [this](FString&& Response)
            {
                bTFOPending = true;
                TFOObjectSnapshotQueue.Enqueue(
                    MakeShared<FString, ESPMode::ThreadSafe>(MoveTemp(Response)));
            });
        TUniquePtr<FRunnableThread> TFOThread(
            FRunnableThread::Create(&TFOWorker, TEXT("OpenBVETFOWorker")));

        FOpenBVEChannelWorker TrainWorker(bStopRequested,
            L"\\\\.\\pipe\\OpenBVE.Unreal.Train", "{\"type\":\"getTrainObjectSnapshot\"}\n",
            TEXT("getTrainObjectSnapshot"), 1.0 / 30.0,
            [this]() { return bInitialSnapshotLoadingComplete.load(std::memory_order_acquire) && !bTrainPending; },
            [this](FString&& Response)
            {
                bTrainPending = true;
                TrainObjectSnapshotQueue.Enqueue(
                    MakeShared<FString, ESPMode::ThreadSafe>(MoveTemp(Response)));
            });
        TUniquePtr<FRunnableThread> TrainThread(
            FRunnableThread::Create(&TrainWorker, TEXT("OpenBVETrainWorker")));

        FOpenBVEChannelWorker CabWorker(bStopRequested,
            L"\\\\.\\pipe\\OpenBVE.Unreal.Cab", "{\"type\":\"getCabObjectSnapshot\"}\n",
            TEXT("getCabObjectSnapshot"), 1.0 / 60.0,
            [this]() { return bInitialSnapshotLoadingComplete.load(std::memory_order_acquire) && !bCabPending; },
            [this](FString&& Response)
            {
                bCabPending = true;
                CabObjectSnapshotQueue.Enqueue(MakeShared<FString, ESPMode::ThreadSafe>(MoveTemp(Response)));
            });
        TUniquePtr<FRunnableThread> CabThread(
            FRunnableThread::Create(&CabWorker, TEXT("OpenBVECabWorker")));

        FOpenBVEChannelWorker OthersWorker(bStopRequested,
            L"\\\\.\\pipe\\OpenBVE.Unreal.Others", "{\"type\":\"getOtherTrainStates\"}\n",
            TEXT("getOtherTrainStates"), 0.008,
            [this]() { return bInitialSnapshotLoadingComplete.load(std::memory_order_acquire); },
            [this](FString&& Response) { OtherTrainQueue.Enqueue(MoveTemp(Response)); });
        TUniquePtr<FRunnableThread> OthersThread(
            FRunnableThread::Create(&OthersWorker, TEXT("OpenBVEOthersWorker")));

        double LastTextureTelemetryTime = FPlatformTime::Seconds();
        int64 TotalTextureRequestsSent = 0;
        int64 TotalTextureResponseCharacters = 0;
        // Keep the worker and its queues alive across transient pipe failures.
        // Failed in-flight requests are returned to their queues before reconnecting.
        while (!bStopRequested)
        {
            if (!ConnectToServer())
            {
                if (!bStopRequested)
                {
                    FPlatformProcess::Sleep(0.5f);
                }
                continue;
            }

            // The ping in ConnectToServer starts a new exporter generation.
            // Wait until OpenBVE has published its first valid player-train state
            // before requesting scenery. This prevents an early empty/incomplete
            // snapshot when Unreal starts while the route is still loading.
            bool bSimulationReady = false;
            double LastReadinessLog = 0.0;
            while (!bStopRequested && !bSimulationReady)
            {
                // getTrainState is hosted on OpenBVE.Simulation.State, not
                // the main OpenBVE.Simulation pipe used for snapshots.
                static const wchar_t* StatePipeName =
                    L"\\\\.\\pipe\\OpenBVE.Simulation.State";
                static const char* StateRequest =
                    "{\"type\":\"getTrainState\"}\n";

                HANDLE StatePipe = INVALID_HANDLE_VALUE;
                if (WaitNamedPipeW(StatePipeName, 1000))
                {
                    StatePipe = CreateFileW(
                        StatePipeName,
                        GENERIC_READ | GENERIC_WRITE,
                        0, nullptr, OPEN_EXISTING, 0, nullptr);
                }

                FString StateResponse;
                bool bStateRequestSucceeded = false;
                if (StatePipe != INVALID_HANDLE_VALUE)
                {
                    DWORD Written = 0;
                    const DWORD RequestLength =
                        static_cast<DWORD>(strlen(StateRequest));
                    if (WriteFile(StatePipe, StateRequest, RequestLength,
                        &Written, nullptr) && Written == RequestLength)
                    {
                        TArray<char> StateBytes;
                        if (ReadOpenBVEFrame(StatePipe, StateBytes, 10.0,
                            [this]() { return bool(bStopRequested); }))
                        {
                            StateBytes.Add('\0');
                            StateResponse = UTF8_TO_TCHAR(StateBytes.GetData());
                            bStateRequestSucceeded = true;
                        }
                    }
                    CloseHandle(StatePipe);
                }

                if (!bStateRequestSucceeded)
                {
                    if (!bStopRequested)
                    {
                        UE_LOG(LogTemp, Warning,
                            TEXT("[OpenBVE IPC] State-channel readiness request failed; retrying."));
                    }
                    FPlatformProcess::Sleep(0.5f);
                    continue;
                }

                TSharedPtr<FJsonObject> StateJson;
                const TSharedRef<TJsonReader<>> Reader =
                    TJsonReaderFactory<>::Create(StateResponse);
                FString StateStatus;
                if (FJsonSerializer::Deserialize(Reader, StateJson) &&
                    StateJson.IsValid() &&
                    StateJson->TryGetStringField(TEXT("status"), StateStatus) &&
                    StateStatus.Equals(TEXT("ok"), ESearchCase::IgnoreCase))
                {
                    bSimulationReady = true;
                    UE_LOG(LogTemp, Display,
                        TEXT("[OpenBVE IPC] OpenBVE simulation is ready; requesting initial static snapshot."));
                    break;
                }

                const double Now = FPlatformTime::Seconds();
                if (Now - LastReadinessLog >= 5.0)
                {
                    UE_LOG(LogTemp, Display,
                        TEXT("[OpenBVE IPC] Waiting for OpenBVE simulation readiness. Latest status: %s"),
                        StateStatus.IsEmpty() ? TEXT("unavailable") : *StateStatus);
                    LastReadinessLog = Now;
                }
                FPlatformProcess::Sleep(0.25f);
            }

            if (bStopRequested || !bSimulationReady)
            {
                continue;
            }

            // Always fetch the full scenery snapshot for this exporter generation
            // before resuming incremental train snapshots.
            {
                FString StaticSnapshotResponse;
                const double StaticSnapshotRequestStartSeconds = FPlatformTime::Seconds();
                if (SendRequest("{\"type\":\"getStaticObjectSnapshot\"}\n", StaticSnapshotResponse, 120.0))
                {
                    const double StaticSnapshotRequestMs =
                        (FPlatformTime::Seconds() - StaticSnapshotRequestStartSeconds) * 1000.0;
                    const int32 StaticSnapshotCharacters = StaticSnapshotResponse.Len();
                    TSharedPtr<FString, ESPMode::ThreadSafe> StaticSnapshotData =
                        MakeShared<FString, ESPMode::ThreadSafe>(MoveTemp(StaticSnapshotResponse));
                    StaticObjectSnapshotQueue.Enqueue(StaticSnapshotData);
                    bStaticPending = true;
                    UE_LOG(LogTemp, Display,
                        TEXT("[OpenBVE IPC PERF] Static snapshot transfer: %.1f ms | %d characters"),
                        StaticSnapshotRequestMs, StaticSnapshotCharacters);
                }
                else
                {
                    if (!bStopRequested)
                    {
                        UE_LOG(LogTemp, Warning,
                            TEXT("[OpenBVE IPC] Static snapshot failed; reconnecting and retrying."));
                    }
                    CloseConnection();
                    continue;
                }
            }

            bool bReconnectRequested = false;
            // Bulk requests share this pipe with getState, so limit how often they run.
            double LastStaticRefresh = FPlatformTime::Seconds();
            double LastTrainRefresh = 0.0;

            while (!bStopRequested && !bReconnectRequested)
            {
                FString Command;
                while (CommandQueue.Dequeue(Command))
                {
                    FTCHARToUTF8 Converted(*Command);
                    FString CommandResponse;
                    if (SendRequest(Converted.Get(), CommandResponse, 15.0))
                    {
                        UE_LOG(LogTemp, Display, TEXT("[OpenBVE IPC] Control response: %s"), *CommandResponse);
                    }
                    else
                    {
                        if (!bStopRequested)
                        {
                            UE_LOG(LogTemp, Error,
                                TEXT("[OpenBVE IPC] Control request failed; preserving command and reconnecting."));
                            CommandQueue.Enqueue(Command);
                            bReconnectRequested = true;
                        }
                        break;
                    }
                }

                if (bStopRequested || bReconnectRequested)
                {
                    break;
                }

                // State polling has priority over bulk transfers. The IPC pipe is
                // synchronous, so a texture or snapshot request can still delay the
                // next sample while it is in flight; do not let a queued texture batch
                // prevent the newest available train state from being requested.
                const double StateRequestMs = 0.0; // State now has its own pipe and thread.

                // State has its own pipe, so drain textures in batches of up to 0.25 s.
                constexpr int32 MaxTextureRequestsPerCycle = 16;
                constexpr int32 MaxQueuedTextureResponses = 1;
                int32 TextureRequestsThisCycle = 0;
                int64 TextureResponseCharactersThisCycle = 0;
                const double TextureBatchStartSeconds = FPlatformTime::Seconds();
                FString TextureRequest;

                while (TextureRequestsThisCycle < MaxTextureRequestsPerCycle &&
                    TextureResponsesQueuedCount.load(std::memory_order_relaxed) < MaxQueuedTextureResponses &&
                    FPlatformTime::Seconds() - TextureBatchStartSeconds < 0.25 &&
                    TextureRequestQueue.Dequeue(TextureRequest))
                {
                    TextureRequestsQueuedCount.fetch_sub(1, std::memory_order_relaxed);
                    FTCHARToUTF8 Converted(*TextureRequest);
                    FString TextureResponse;

                    if (SendRequest(Converted.Get(), TextureResponse, 25.0))
                    {
                        // Increment before enqueue so the consumer cannot dequeue
                        // and decrement the counter before it has been incremented.
                        TextureResponsesQueuedCount.fetch_add(1, std::memory_order_relaxed);
                        TextureResponseQueue.Enqueue(MoveTemp(TextureResponse));
                        ++TextureRequestsThisCycle;
                        ++TotalTextureRequestsSent;
                        TextureResponseCharactersThisCycle += TextureResponse.Len();
                        TotalTextureResponseCharacters += TextureResponse.Len();
                    }
                    else
                    {
                        if (!bStopRequested)
                        {
                            UE_LOG(LogTemp, Error,
                                TEXT("[OpenBVE IPC] Texture request timed out or failed: %s. Importer retry tracking will requeue it."),
                                *TextureRequest);
                            // The importer owns per-texture retry limits and will
                            // enqueue this ID again. Do not duplicate its in-flight
                            // request here; retain all other queued requests.
                            bReconnectRequested = true;
                        }
                        break;
                    }
                }

                const double TextureBatchMs =
                    (FPlatformTime::Seconds() - TextureBatchStartSeconds) * 1000.0;
                if (bStopRequested || bReconnectRequested)
                {
                    break;
                }

                const bool bTextureQueueHasPendingRequests =
                    TextureRequestsQueuedCount.load(std::memory_order_relaxed) > 0;
                const bool bTrainSnapshotDeferred =
                    TextureRequestsThisCycle > 0 || bTextureQueueHasPendingRequests;

                // Only the first load uses this pipe; TrainWorker takes over afterwards.
                if (!bInitialSnapshotLoadingComplete.load(std::memory_order_acquire) &&
                    !bTrainSnapshotDeferred && !bTrainPending &&
                    FPlatformTime::Seconds() - LastTrainRefresh >= 1.0 / 30.0)
                {
                    FString TrainSnapshotResponse;
                    LastTrainRefresh = FPlatformTime::Seconds();
                    if (SendRequest(
                        "{\"type\":\"getTrainObjectSnapshot\"}\n",
                        TrainSnapshotResponse,
                        120.0))
                    {
                        const int32 TrainSnapshotCharacters = TrainSnapshotResponse.Len();
                        TSharedPtr<FString, ESPMode::ThreadSafe> TrainSnapshotData =
                            MakeShared<FString, ESPMode::ThreadSafe>(MoveTemp(TrainSnapshotResponse));
                        TrainObjectSnapshotQueue.Enqueue(TrainSnapshotData);
                        bTrainPending = true;
                        UE_LOG(LogTemp, Display,
                            TEXT("[OpenBVE IPC] Train-object snapshot received (%d characters)."),
                            TrainSnapshotCharacters);
                    }
                    else
                    {
                        if (!bStopRequested)
                        {
                            UE_LOG(LogTemp, Warning,
                                TEXT("[OpenBVE IPC] Train snapshot request failed; reconnecting."));
                            bReconnectRequested = true;
                        }
                        break;
                    }
                }

                // Refresh visible static scenery as OpenBVE's camera/visibility window moves.
                // Stable instance IDs let Unreal update existing components rather than duplicate them.
                if (bInitialSnapshotLoadingComplete.load(std::memory_order_acquire) &&
                    !bTrainSnapshotDeferred &&
                    !bStaticPending &&
                    FPlatformTime::Seconds() - LastStaticRefresh >= 5.0)
                {
                    LastStaticRefresh = FPlatformTime::Seconds();
                    FString RefreshedStaticSnapshot;
                    if (!SendRequest("{\"type\":\"getStaticObjectSnapshot\"}\n",
                        RefreshedStaticSnapshot, 120.0))
                    {
                        if (!bStopRequested)
                        {
                            UE_LOG(LogTemp, Warning,
                                TEXT("[OpenBVE IPC] Static scenery refresh failed; reconnecting."));
                            bReconnectRequested = true;
                        }
                        break;
                    }
                    StaticObjectSnapshotQueue.Enqueue(
                        MakeShared<FString, ESPMode::ThreadSafe>(MoveTemp(RefreshedStaticSnapshot)));
                    bStaticPending = true;
                }

                const double TelemetryTime = FPlatformTime::Seconds();
                if (TelemetryTime - LastTextureTelemetryTime >= 2.0)
                {
                    const int32 QueuedTextureRequests =
                        TextureRequestsQueuedCount.load(std::memory_order_relaxed);
                    UE_LOG(LogTemp, Display,
                        TEXT("[OpenBVE IPC PERF] Texture queue: %d | Sent total: %lld | Response characters total: %lld | Last batch: %d requests / %.1f ms / %lld characters | State request: %.1f ms | Train snapshot deferred: %d"),
                        QueuedTextureRequests,
                        TotalTextureRequestsSent,
                        TotalTextureResponseCharacters,
                        TextureRequestsThisCycle,
                        TextureBatchMs,
                        TextureResponseCharactersThisCycle,
                        StateRequestMs,
                        bTrainSnapshotDeferred ? 1 : 0);
                    LastTextureTelemetryTime = TelemetryTime;
                }

                if (!bStopRequested && !bReconnectRequested)
                {
                    const float SleepSeconds =
                        TextureRequestsThisCycle > 0 ? 0.001f : 0.005f;
                    FPlatformProcess::Sleep(SleepSeconds);
                }
            }

            CloseConnection();
            if (bReconnectRequested && !bStopRequested)
            {
                UE_LOG(LogTemp, Warning,
                    TEXT("[OpenBVE IPC] Reconnecting after transport failure; queued requests are retained."));
                FPlatformProcess::Sleep(0.25f);
            }
        }
        CloseConnection();
#endif
        return 0;
    }

    virtual void Stop() override
    {
        UE_LOG(LogTemp, Warning,
            TEXT("[OpenBVE IPC DEBUG] Worker Stop() called."));

        bStopRequested = true;
    }

    void SetInitialSnapshotLoadingComplete(bool bComplete)
    {
        bInitialSnapshotLoadingComplete.store(bComplete, std::memory_order_release);
    }

    bool IsInitialSnapshotLoadingComplete() const
    {
        return bInitialSnapshotLoadingComplete.load(std::memory_order_acquire);
    }

    void QueueGetTexture(
        const FString& TextureId,
        bool bIncludePixels)
    {
        if (TextureId.IsEmpty())
        {
            return;
        }

        FString Request = FString::Printf(
            TEXT("{\"type\":\"getTexture\",\"textureId\":\"%s\",\"includePixels\":%s}\n"),
            *TextureId,
            bIncludePixels ? TEXT("true") : TEXT("false")
        );
        

        TextureRequestsQueuedCount.fetch_add(1, std::memory_order_relaxed);
        UE_LOG(LogTemp, Display, TEXT("[OpenBVE Texture Timeline] IPC_QUEUE UTC=%.6f ID=%s IncludePixels=%d"), FPlatformTime::Seconds(), *TextureId, bIncludePixels ? 1 : 0);
        TextureRequestQueue.Enqueue(Request);
    }
    void QueueSetHandles(
        int32 Power,
        int32 Brake,
        int32 Reverser
    )
    {
        FString Command = FString::Printf(
            TEXT(
                "{\"type\":\"setHandles\","
                "\"powerNotch\":%d,"
                "\"brakeNotch\":%d,"
                "\"reverser\":%d}\n"
            ),
            Power,
            Brake,
            Reverser
        );

        CommandQueue.Enqueue(Command);
    }

    bool DequeueResponse(FString& OutResponse)
    {
        return ResponseQueue.Dequeue(OutResponse);
    }

    bool DequeueStaticObjectSnapshot(TSharedPtr<FString, ESPMode::ThreadSafe>& OutResponse)
    {
        return StaticObjectSnapshotQueue.Dequeue(OutResponse);
    }

    bool DequeueTrainObjectSnapshot(TSharedPtr<FString, ESPMode::ThreadSafe>& OutResponse)
    {
        return TrainObjectSnapshotQueue.Dequeue(OutResponse);
    }

    bool DequeueDynamicObjectSnapshot(TSharedPtr<FString, ESPMode::ThreadSafe>& OutResponse)
    {
        return DynamicObjectSnapshotQueue.Dequeue(OutResponse);
    }

    bool DequeueTFOObjectSnapshot(TSharedPtr<FString, ESPMode::ThreadSafe>& OutResponse)
    {
        return TFOObjectSnapshotQueue.Dequeue(OutResponse);
    }

    bool DequeueCabObjectSnapshot(TSharedPtr<FString, ESPMode::ThreadSafe>& OutResponse)
    {
        return CabObjectSnapshotQueue.Dequeue(OutResponse);
    }
    bool DequeueTextureResponse(FString& OutResponse)
    {
        if (!TextureResponseQueue.Dequeue(OutResponse))
        {
            return false;
        }

        TextureResponsesQueuedCount.fetch_sub(1, std::memory_order_relaxed);
        return true;
    }

private:

#if PLATFORM_WINDOWS
    bool ConnectToServer()
    {
        const wchar_t* PipeName = L"\\\\.\\pipe\\OpenBVE.Unreal";
        HANDLE Handle = INVALID_HANDLE_VALUE;

        while (!bStopRequested)
        {
            Handle = CreateFileW(
                PipeName, GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                OPEN_EXISTING, 0, nullptr);

            if (Handle != INVALID_HANDLE_VALUE)
            {
                break;
            }

            WaitNamedPipeW(PipeName, 1000);
            FPlatformProcess::Sleep(0.1f);
        }

        if (bStopRequested || Handle == INVALID_HANDLE_VALUE)
        {
            return false;
        }

        PipeHandle = Handle;
        UE_LOG(LogTemp, Display, TEXT("[OpenBVE IPC] Worker connected."));

        FString PingResponse;
        if (!SendRequest("{\"type\":\"ping\"}\n", PingResponse, 10.0))
        {
            if (!bStopRequested)
            {
                UE_LOG(LogTemp, Error,
                    TEXT("[OpenBVE IPC] Ping failed; connection will be retried."));
            }
            CloseConnection();
            return false;
        }

        bInitialSnapshotLoadingComplete.store(false, std::memory_order_release);
        UE_LOG(LogTemp, Display, TEXT("[OpenBVE IPC] Ping successful; waiting for initial snapshot import before car-state polling."));
        return true;
    }
#endif

    FThreadSafeBool bStopRequested = false;
    std::atomic<bool> bInitialSnapshotLoadingComplete{ false };

    TQueue<FString, EQueueMode::Mpsc> CommandQueue;

    TQueue<FString, EQueueMode::Mpsc> ResponseQueue;

    TQueue<TSharedPtr<FString, ESPMode::ThreadSafe>, EQueueMode::Mpsc> StaticObjectSnapshotQueue;
    TQueue<TSharedPtr<FString, ESPMode::ThreadSafe>, EQueueMode::Mpsc> TrainObjectSnapshotQueue;
    TQueue<TSharedPtr<FString, ESPMode::ThreadSafe>, EQueueMode::Mpsc> DynamicObjectSnapshotQueue;
    TQueue<TSharedPtr<FString, ESPMode::ThreadSafe>, EQueueMode::Mpsc> TFOObjectSnapshotQueue;
    TQueue<TSharedPtr<FString, ESPMode::ThreadSafe>, EQueueMode::Mpsc> CabObjectSnapshotQueue;

    TQueue<FString, EQueueMode::Mpsc> TextureRequestQueue;
    std::atomic<int32> TextureRequestsQueuedCount{ 0 };
    std::atomic<int32> TextureResponsesQueuedCount{ 0 };

    TQueue<FString, EQueueMode::Mpsc> TextureResponseQueue;

#if PLATFORM_WINDOWS

    HANDLE PipeHandle = INVALID_HANDLE_VALUE;

    bool SendRequest(
        const char* Request,
        FString& OutResponse,
        double ResponseTimeoutSeconds = 30.0
    )
    {
        if (PipeHandle == INVALID_HANDLE_VALUE)
        {
            return false;
        }

        DWORD TotalBytes = static_cast<DWORD>(
            strlen(Request)
            );

        DWORD TotalWritten = 0;

        while (TotalWritten < TotalBytes && !bStopRequested)
        {
            DWORD BytesWritten = 0;

            BOOL Result = WriteFile(
                PipeHandle,
                Request + TotalWritten,
                TotalBytes - TotalWritten,
                &BytesWritten,
                nullptr
            );

            if (!Result || BytesWritten == 0)
            {
                UE_LOG(LogTemp, Error,
                    TEXT("[OpenBVE IPC DEBUG] WriteFile failed. Error: %lu"),
                    GetLastError());
                return false;
            }

            TotalWritten += BytesWritten;
        }

        if (bStopRequested)
        {
            return false;
        }

        TArray<char> Response;
        const double ResponseStartSeconds = FPlatformTime::Seconds();
        bool bTimedOut = false;

        if (!ReadOpenBVEFrame(PipeHandle, Response, ResponseTimeoutSeconds,
            [this]() { return bool(bStopRequested); }, &bTimedOut))
        {
            // Intentional shutdown is not a transport failure.
            if (!bStopRequested)
            {
                UE_LOG(LogTemp, Error,
                    TEXT("[OpenBVE IPC] %s after %.1f seconds. Request: %s"),
                    bTimedOut ? TEXT("Response timeout") : TEXT("Response failed"),
                    FPlatformTime::Seconds() - ResponseStartSeconds, UTF8_TO_TCHAR(Request));
            }
            return false;
        }

        {
            struct FRequestStats { int32 Count = 0; double Ms = 0.0; int64 Bytes = 0; };
            const FString Name = UTF8_TO_TCHAR(Request);
            const TCHAR* Kinds[] = { TEXT("getStaticObjectSnapshot"), TEXT("getTrainObjectSnapshot"),
                TEXT("getDynamicObjectSnapshot"), TEXT("getTrainState"), TEXT("getTexture") };
            static FRequestStats Stats[5];
            static double LastReport = FPlatformTime::Seconds();
            const double Now = FPlatformTime::Seconds();
            for (int32 i = 0; i < 5; ++i)
            {
                if (Name.Contains(Kinds[i]))
                {
                    ++Stats[i].Count;
                    Stats[i].Ms += (Now - ResponseStartSeconds) * 1000.0;
                    Stats[i].Bytes += Response.Num();
                }
            }
            if (Now - LastReport >= 5.0)
            {
                for (int32 i = 0; i < 5; ++i)
                {
                    if (Stats[i].Count > 0)
                    {
                        UE_LOG(LogTemp, Display, TEXT("[OpenBVE IPC PERF] %s | %.1f per s | avg %.1f ms | avg %lld bytes"),
                            Kinds[i], Stats[i].Count / (Now - LastReport), Stats[i].Ms / Stats[i].Count,
                            Stats[i].Bytes / Stats[i].Count);
                    }
                    Stats[i] = FRequestStats();
                }
                LastReport = Now;
            }
        }
        Response.Add('\0');

        OutResponse = UTF8_TO_TCHAR(Response.GetData());

        return true;
    }

    void CloseConnection()
    {
        if (PipeHandle != INVALID_HANDLE_VALUE)
        {
            CloseHandle(PipeHandle);

            PipeHandle = INVALID_HANDLE_VALUE;

            UE_LOG(
                LogTemp,
                Display,
                TEXT("[OpenBVE IPC] Connection closed.")
            );
        }
    }

#endif
};

// ============================================================
// Unreal Actor
// ============================================================

AOpenBVEIpcActor::AOpenBVEIpcActor()
{
    PrimaryActorTick.bCanEverTick = true;
}

void AOpenBVEIpcActor::BeginPlay()
{
    Super::BeginPlay();

    StartWorker();
}

void AOpenBVEIpcActor::Tick(float DeltaTime)
{
    Super::Tick(DeltaTime);

    if (Worker == nullptr)
    {
        return;
    }

    FString Response;
    FString LatestStateResponse;
    int32 SupersededStateResponses = 0;

    // Keep only the newest car-state sample. Older queued samples are stale by
    // definition and should not consume game-thread time during large imports.
    while (Worker->DequeueResponse(Response))
    {
        if (!LatestStateResponse.IsEmpty())
        {
            ++SupersededStateResponses;
        }
        LatestStateResponse = MoveTemp(Response);
    }

    if (!LatestStateResponse.IsEmpty())
    {
        if (Worker->IsInitialSnapshotLoadingComplete())
        {
            ParseStateResponse(LatestStateResponse);
        }
        else
        {
            UE_LOG(LogTemp, Verbose,
                TEXT("[OpenBVE IPC] Discarded car-state response while initial snapshots are loading."));
        }
    }

    if (SupersededStateResponses > 0)
    {
        UE_LOG(LogTemp, Verbose,
            TEXT("[OpenBVE IPC] Coalesced %d superseded car-state responses."),
            SupersededStateResponses);
    }

    const double SnapshotHandoffStartSeconds = FPlatformTime::Seconds();
    int32 SnapshotHandoffs = 0;
    int32 SnapshotCharactersHandedOff = 0;
    int32 DynamicObjectSnapshotCharacters = 0;

    // Pending flags remain set until the importer explicitly reports completion.
    // Dequeuing a JSON buffer is only a handoff, not the end of its import.

    TSharedPtr<FString, ESPMode::ThreadSafe> SnapshotResponse;
    while (Worker->DequeueStaticObjectSnapshot(SnapshotResponse))
    {
        SnapshotCharactersHandedOff += SnapshotResponse.IsValid() ? SnapshotResponse->Len() : 0;
        StaticObjectSnapshotJson = MoveTemp(SnapshotResponse);
        StaticObjectSnapshotReceived = StaticObjectSnapshotJson.IsValid();
        ++StaticObjectSnapshotRevision;
        ++SnapshotHandoffs;
    }

    bool bNewDynamicSnapshot = false;
    TSharedPtr<FString, ESPMode::ThreadSafe> DynamicSnapshotResponse;
    while (Worker->DequeueDynamicObjectSnapshot(DynamicSnapshotResponse))
    {
        DynamicObjectSnapshotCharacters += DynamicSnapshotResponse.IsValid() ? DynamicSnapshotResponse->Len() : 0;
        LatestDynamicObjectSnapshotJson = MoveTemp(DynamicSnapshotResponse);
        bNewDynamicSnapshot = LatestDynamicObjectSnapshotJson.IsValid();
        ++SnapshotHandoffs;
    }

    bool bNewTFOSnapshot = false;
    TSharedPtr<FString, ESPMode::ThreadSafe> TFOSnapshotResponse;
    while (Worker->DequeueTFOObjectSnapshot(TFOSnapshotResponse))
    {
        SnapshotCharactersHandedOff += TFOSnapshotResponse.IsValid() ? TFOSnapshotResponse->Len() : 0;
        LatestTFOObjectSnapshotJson = MoveTemp(TFOSnapshotResponse);
        bNewTFOSnapshot = LatestTFOObjectSnapshotJson.IsValid();
        ++SnapshotHandoffs;
    }

    if (bNewDynamicSnapshot || bNewTFOSnapshot)
    {
        PublishMergedDynamicAndTFOSnapshot(bNewDynamicSnapshot, bNewTFOSnapshot);
    }

    TSharedPtr<FString, ESPMode::ThreadSafe> CabSnapshotResponse;
    while (Worker->DequeueCabObjectSnapshot(CabSnapshotResponse))
    {
        SnapshotCharactersHandedOff += CabSnapshotResponse.IsValid() ? CabSnapshotResponse->Len() : 0;
        CabObjectSnapshotJson = MoveTemp(CabSnapshotResponse);
        CabObjectSnapshotReceived = CabObjectSnapshotJson.IsValid();
        ++CabObjectSnapshotRevision;
        ++SnapshotHandoffs;
    }

    TSharedPtr<FString, ESPMode::ThreadSafe> TrainSnapshotResponse;
    while (Worker->DequeueTrainObjectSnapshot(TrainSnapshotResponse))
    {
        SnapshotCharactersHandedOff += TrainSnapshotResponse.IsValid() ? TrainSnapshotResponse->Len() : 0;
        TrainObjectSnapshotJson = MoveTemp(TrainSnapshotResponse);
        TrainObjectSnapshotReceived = TrainObjectSnapshotJson.IsValid();
        ++TrainObjectSnapshotRevision;
        ++SnapshotHandoffs;
    }

    if (DynamicObjectSnapshotCharacters > 0)
    {
        UE_LOG(LogTemp, Display,
            TEXT("[OpenBVE IPC] Dynamic scenery snapshot handed off | Characters=%d | Revision=%d"),
            DynamicObjectSnapshotCharacters, DynamicObjectSnapshotRevision);
    }

    const double SnapshotHandoffMs =
        (FPlatformTime::Seconds() - SnapshotHandoffStartSeconds) * 1000.0;
    if (SnapshotHandoffs > 0)
    {
        UE_LOG(
            LogTemp,
            Display,
            TEXT("[OpenBVE IPC PERF] Game-thread snapshot handoff: %.3f ms | Snapshots: %d | Characters: %d"),
            SnapshotHandoffMs,
            SnapshotHandoffs,
            SnapshotCharactersHandedOff
        );
    }
}

void AOpenBVEIpcActor::EndPlay(
    const EEndPlayReason::Type EndPlayReason
)
{
    UE_LOG(LogTemp, Warning,
        TEXT("[OpenBVE IPC DEBUG] Actor EndPlay called. Reason: %d"),
        static_cast<int32>(EndPlayReason));

    StopWorker();

    Super::EndPlay(EndPlayReason);
}

// ============================================================
// Control interface
// ============================================================

void AOpenBVEIpcActor::SetTrainHandles(
    int32 NewPowerNotch,
    int32 NewBrakeNotch,
    int32 NewReverser
)
{
    if (Worker == nullptr)
    {
        UE_LOG(
            LogTemp,
            Warning,
            TEXT("[OpenBVE IPC] Cannot send controls: worker unavailable.")
        );

        return;
    }

    Worker->QueueSetHandles(
        NewPowerNotch,
        NewBrakeNotch,
        NewReverser
    );

    UE_LOG(
        LogTemp,
        Display,
        TEXT(
            "[OpenBVE IPC] Queued handles: "
            "Power=%d Brake=%d Reverser=%d"
        ),
        NewPowerNotch,
        NewBrakeNotch,
        NewReverser
    );
}


void AOpenBVEIpcActor::RequestTexture(
    const FString& TextureId,
    bool bIncludePixels)
{
    if (Worker == nullptr)
    {
        UE_LOG(
            LogTemp,
            Warning,
            TEXT("[OpenBVE IPC] Cannot request texture: worker unavailable.")
        );

        return;
    }

    Worker->QueueGetTexture(TextureId, bIncludePixels);
}

void AOpenBVEIpcActor::PublishMergedDynamicAndTFOSnapshot(bool bNewDynamic, bool bNewTFO)
{
    // Publish whichever channel has fresh data. Ordinary animated scenery must
    // never wait for the independent TFO channel to become available.
    if (!bNewDynamic && !bNewTFO)
    {
        return;
    }

    const bool bHasDynamic = LatestDynamicObjectSnapshotJson.IsValid();
    const bool bHasTFO = LatestTFOObjectSnapshotJson.IsValid();
    if (!bHasDynamic && !bHasTFO)
    {
        return;
    }

    TSharedPtr<FJsonObject> DynamicRoot;
    TSharedPtr<FJsonObject> TFORoot;
    TSharedPtr<FJsonObject> DynamicData;
    TSharedPtr<FJsonObject> TFOData;

    if (bHasDynamic)
    {
        const TSharedRef<TJsonReader<>> Reader =
            TJsonReaderFactory<>::Create(*LatestDynamicObjectSnapshotJson);
        const TSharedPtr<FJsonObject>* DynamicDataField = nullptr;
        if (!FJsonSerializer::Deserialize(Reader, DynamicRoot) || !DynamicRoot.IsValid())
        {
            UE_LOG(LogTemp, Error,
                TEXT("[OpenBVE IPC] Could not parse dynamic scenery snapshot; leaving its request pending."));
            return;
        }

        // OpenBVE packs instances into base64 instanceData and clears the JSON
        // instances array. Expand each channel before merging, otherwise the
        // merge below silently drops every packed instance.
        OpenBVEMeshStore::ExpandInstances(DynamicRoot);

        if (!DynamicRoot->TryGetObjectField(TEXT("dynamicObjects"), DynamicDataField) ||
            DynamicDataField == nullptr || !DynamicDataField->IsValid())
        {
            UE_LOG(LogTemp, Error,
                TEXT("[OpenBVE IPC] Could not parse dynamic scenery snapshot; leaving its request pending."));
            return;
        }
        DynamicData = *DynamicDataField;
    }

    if (bHasTFO)
    {
        const TSharedRef<TJsonReader<>> Reader =
            TJsonReaderFactory<>::Create(*LatestTFOObjectSnapshotJson);
        const TSharedPtr<FJsonObject>* TFODataField = nullptr;
        if (!FJsonSerializer::Deserialize(Reader, TFORoot) || !TFORoot.IsValid())
        {
            UE_LOG(LogTemp, Error,
                TEXT("[OpenBVE IPC] Could not parse TFO snapshot; leaving its request pending."));
            return;
        }

        // TFO snapshots use the same packed instanceData format as dynamic
        // scenery. Expand them independently before combining their arrays.
        OpenBVEMeshStore::ExpandInstances(TFORoot);

        if (!TFORoot->TryGetObjectField(TEXT("dynamicObjects"), TFODataField) ||
            TFODataField == nullptr || !TFODataField->IsValid())
        {
            UE_LOG(LogTemp, Error,
                TEXT("[OpenBVE IPC] Could not parse TFO snapshot; leaving its request pending."));
            return;
        }
        TFOData = *TFODataField;
    }

    // Use the dynamic response as the envelope when available. If TFO arrives
    // first, its envelope is sufficient for the existing dynamic importer.
    TSharedPtr<FJsonObject> MergedRoot = bHasDynamic ? DynamicRoot : TFORoot;
    TSharedPtr<FJsonObject> MergedData = MakeShared<FJsonObject>();

    auto AppendArrayField = [](const TSharedPtr<FJsonObject>& Destination,
        const TSharedPtr<FJsonObject>& Source, const TCHAR* Field)
    {
        if (!Source.IsValid())
        {
            return;
        }
        const TArray<TSharedPtr<FJsonValue>>* SourceValues = nullptr;
        if (!Source->TryGetArrayField(Field, SourceValues) || !SourceValues)
        {
            return;
        }
        TArray<TSharedPtr<FJsonValue>> Combined;
        const TArray<TSharedPtr<FJsonValue>>* ExistingValues = nullptr;
        if (Destination->TryGetArrayField(Field, ExistingValues) && ExistingValues)
        {
            Combined = *ExistingValues;
        }
        Combined.Append(*SourceValues);
        Destination->SetArrayField(Field, MoveTemp(Combined));
    };

    AppendArrayField(MergedData, DynamicData, TEXT("meshDefinitions"));
    AppendArrayField(MergedData, TFOData, TEXT("meshDefinitions"));
    AppendArrayField(MergedData, DynamicData, TEXT("instances"));
    AppendArrayField(MergedData, TFOData, TEXT("instances"));
    AppendArrayField(MergedData, DynamicData, TEXT("activeInstanceIds"));
    AppendArrayField(MergedData, TFOData, TEXT("activeInstanceIds"));

    const TArray<TSharedPtr<FJsonValue>>* CarTransforms = nullptr;
    if (TFOData.IsValid() && TFOData->TryGetArrayField(TEXT("carTransforms"), CarTransforms) && CarTransforms)
    {
        MergedData->SetArrayField(TEXT("carTransforms"), *CarTransforms);
    }
    else
    {
        AppendArrayField(MergedData, DynamicData, TEXT("carTransforms"));
    }

    MergedRoot->SetStringField(TEXT("type"), TEXT("dynamicObjectSnapshot"));
    MergedRoot->SetObjectField(TEXT("dynamicObjects"), MergedData);

    FString MergedJson;
    const TSharedRef<TJsonWriter<>> Writer = TJsonWriterFactory<>::Create(&MergedJson);
    if (!FJsonSerializer::Serialize(MergedRoot.ToSharedRef(), Writer))
    {
        UE_LOG(LogTemp, Error, TEXT("[OpenBVE IPC] Failed to serialize dynamic/TFO snapshot."));
        return;
    }

    DynamicObjectSnapshotJson =
        MakeShared<FString, ESPMode::ThreadSafe>(MoveTemp(MergedJson));
    DynamicObjectSnapshotReceived = true;
    ++DynamicObjectSnapshotRevision;
    bPublishedSnapshotIncludesTFO = bHasTFO;

    const TArray<TSharedPtr<FJsonValue>>* DynamicInstances = nullptr;
    const TArray<TSharedPtr<FJsonValue>>* TFOInstances = nullptr;
    const int32 DynamicCount = DynamicData.IsValid() &&
        DynamicData->TryGetArrayField(TEXT("instances"), DynamicInstances) && DynamicInstances
        ? DynamicInstances->Num() : 0;
    const int32 TFOCount = TFOData.IsValid() &&
        TFOData->TryGetArrayField(TEXT("instances"), TFOInstances) && TFOInstances
        ? TFOInstances->Num() : 0;

    UE_LOG(LogTemp, Display,
        TEXT("[OpenBVE IPC] Published dynamic/TFO snapshot | Dynamic=%d | TFO=%d | NewDynamic=%d | NewTFO=%d | IncludesTFO=%d | Revision=%d | JSON=%d chars"),
        DynamicCount, TFOCount, bNewDynamic ? 1 : 0, bNewTFO ? 1 : 0,
        bPublishedSnapshotIncludesTFO ? 1 : 0,
        DynamicObjectSnapshotRevision, DynamicObjectSnapshotJson->Len());
}

void AOpenBVEIpcActor::NotifySnapshotImportComplete(
    bool bTrainSnapshot,
    bool bDynamicSnapshot,
    bool bCabSnapshot)
{
    if (Worker == nullptr)
    {
        return;
    }

    if (bCabSnapshot)
    {
        Worker->bCabPending.store(false, std::memory_order_release);
    }
    else if (bTrainSnapshot)
    {
        Worker->bTrainPending.store(false, std::memory_order_release);
    }
    else if (bDynamicSnapshot)
    {
        Worker->bDynamicPending.store(false, std::memory_order_release);
        if (bPublishedSnapshotIncludesTFO)
        {
            Worker->bTFOPending.store(false, std::memory_order_release);
        }
    }
    else
    {
        Worker->bStaticPending.store(false, std::memory_order_release);
    }

    UE_LOG(LogTemp, Verbose,
        TEXT("[OpenBVE IPC] %s snapshot import completed; next refresh may be requested."),
        bCabSnapshot ? TEXT("Cab") : bTrainSnapshot ? TEXT("Train") :
            (bDynamicSnapshot ? TEXT("Dynamic") : TEXT("Scenery")));
}

void AOpenBVEIpcActor::SetInitialSnapshotLoadingComplete(bool bComplete)
{
    if (Worker != nullptr)
    {
        Worker->SetInitialSnapshotLoadingComplete(bComplete);
    }

    UE_LOG(LogTemp, Display,
        TEXT("[OpenBVE IPC] Initial snapshot loading %s; car-state polling %s."),
        bComplete ? TEXT("completed") : TEXT("reset"),
        bComplete ? TEXT("enabled") : TEXT("paused"));
}

bool AOpenBVEIpcActor::DequeueOtherTrainStates(FString& OutResponse)
{
    return Worker && Worker->OtherTrainQueue.Dequeue(OutResponse);
}

bool AOpenBVEIpcActor::HasQueuedTextureRequests() const
{
    return Worker && Worker->HasQueuedTextureRequests();
}

bool AOpenBVEIpcActor::DequeueTextureResponse(FString& OutResponse)
{
    if (Worker == nullptr)
    {
        return false;
    }

    return Worker->DequeueTextureResponse(OutResponse);
}
// ============================================================
// Worker management
// ============================================================

void AOpenBVEIpcActor::StartWorker()
{
    if (Worker != nullptr)
    {
        return;
    }

    Worker = new FOpenBVEIpcWorker();

    WorkerThread = FRunnableThread::Create(
        Worker,
        TEXT("OpenBVE_IPC_Worker"),
        0,
        TPri_Normal
    );

    if (WorkerThread == nullptr)
    {
        delete Worker;
        Worker = nullptr;

        UE_LOG(
            LogTemp,
            Error,
            TEXT("[OpenBVE IPC] Failed to create worker thread.")
        );
    }
}

void AOpenBVEIpcActor::StopWorker()
{
    if (Worker != nullptr)
    {
        Worker->Stop();
    }

    if (WorkerThread != nullptr)
    {
        WorkerThread->WaitForCompletion();

        delete WorkerThread;
        WorkerThread = nullptr;
    }

    if (Worker != nullptr)
    {
        delete Worker;
        Worker = nullptr;
    }

    UE_LOG(
        LogTemp,
        Display,
        TEXT("[OpenBVE IPC] Worker stopped.")
    );
}

// ============================================================
// JSON parsing
// ============================================================

bool AOpenBVEIpcActor::ParseStateResponse(
    const FString& ResponseText
)
{
    // Keep diagnostics sparse because state responses arrive continuously.
    static int32 StateResponseDiagnosticCount = 0;
    ++StateResponseDiagnosticCount;
    const bool bLogStateResponseDiagnostic =
        StateResponseDiagnosticCount <= 3 ||
        (StateResponseDiagnosticCount % 350) == 0;

    TSharedPtr<FJsonObject> RootObject;

    TSharedRef<TJsonReader<>> Reader =
        TJsonReaderFactory<>::Create(ResponseText);

    if (!FJsonSerializer::Deserialize(Reader, RootObject)
        || !RootObject.IsValid())
    {
        if (bLogStateResponseDiagnostic)
        {
            UE_LOG(
                LogTemp,
                Warning,
                TEXT("[OpenBVE State IPC Diagnostic] JSON parse failed | ResponseLength=%d | Prefix=%s"),
                ResponseText.Len(),
                *ResponseText.Left(600));
        }
        return false;
    }

    FString ResponseType;
    FString ResponseStatus;

    RootObject->TryGetStringField(
        TEXT("type"),
        ResponseType
    );

    RootObject->TryGetStringField(
        TEXT("status"),
        ResponseStatus
    );

    if (ResponseType != TEXT("state")
        || ResponseStatus != TEXT("ok"))
    {
        if (bLogStateResponseDiagnostic)
        {
            FString ResponseMessage;
            RootObject->TryGetStringField(TEXT("message"), ResponseMessage);

            UE_LOG(
                LogTemp,
                Warning,
                TEXT("[OpenBVE State IPC Diagnostic] Rejected response header | Type=%s | Status=%s | Message=%s | Raw=%s"),
                *ResponseType,
                *ResponseStatus,
                *ResponseMessage,
                *ResponseText.Left(600));
        }
        return false;
    }

    const TSharedPtr<FJsonObject>* StateObject = nullptr;
    if (!RootObject->TryGetObjectField(TEXT("state"), StateObject)
        || StateObject == nullptr
        || !StateObject->IsValid())
    {
        if (bLogStateResponseDiagnostic)
        {
            UE_LOG(
                LogTemp,
                Warning,
                TEXT("[OpenBVE State IPC Diagnostic] Missing or invalid nested state object | Raw=%s"),
                *ResponseText.Left(600));
        }
        return false;
    }

    const TSharedPtr<FJsonObject>& State = *StateObject;

    if (bLogStateResponseDiagnostic)
    {
        const bool bHasCameraField =
            State->Values.Find(TEXT("camera")) != nullptr;
        FString CameraFieldType = TEXT("missing");
        if (bHasCameraField && State->Values[TEXT("camera")].IsValid())
        {
            switch (State->Values[TEXT("camera")]->Type)
            {
            case EJson::Object: CameraFieldType = TEXT("object"); break;
            case EJson::Null: CameraFieldType = TEXT("null"); break;
            case EJson::Array: CameraFieldType = TEXT("array"); break;
            default: CameraFieldType = TEXT("non-object"); break;
            }
        }

        UE_LOG(
            LogTemp,
            Warning,
            TEXT("[OpenBVE State IPC Diagnostic] Response=%d | Length=%d | Type=%s | Status=%s | CameraField=%s"),
            StateResponseDiagnosticCount,
            ResponseText.Len(),
            *ResponseType,
            *ResponseStatus,
            *CameraFieldType);
    }

    // ============================================================
    // Parse OpenBVE camera state
    // ============================================================

    CameraStateValid = false;

    const TSharedPtr<FJsonObject>* CameraObject = nullptr;

    if (State->TryGetObjectField(
        TEXT("camera"),
        CameraObject)
        && CameraObject
        && CameraObject->IsValid())
    {
        const TSharedPtr<FJsonObject>& Camera = *CameraObject;

        Camera->TryGetNumberField(TEXT("x"), CameraState.X);
        Camera->TryGetNumberField(TEXT("y"), CameraState.Y);
        Camera->TryGetNumberField(TEXT("z"), CameraState.Z);

        Camera->TryGetNumberField(TEXT("directionX"), CameraState.DirectionX);
        Camera->TryGetNumberField(TEXT("directionY"), CameraState.DirectionY);
        Camera->TryGetNumberField(TEXT("directionZ"), CameraState.DirectionZ);

        Camera->TryGetNumberField(TEXT("upX"), CameraState.UpX);
        Camera->TryGetNumberField(TEXT("upY"), CameraState.UpY);
        Camera->TryGetNumberField(TEXT("upZ"), CameraState.UpZ);

        Camera->TryGetNumberField(TEXT("sideX"), CameraState.SideX);
        Camera->TryGetNumberField(TEXT("sideY"), CameraState.SideY);
        Camera->TryGetNumberField(TEXT("sideZ"), CameraState.SideZ);

        Camera->TryGetNumberField(
            TEXT("verticalViewingAngle"),
            CameraState.VerticalViewingAngle);

        Camera->TryGetNumberField(
            TEXT("horizontalViewingAngle"),
            CameraState.HorizontalViewingAngle);

        // Do not let a missing or malformed camera-mode field silently
        // default to exterior mode. Camera transform and mode validity are
        // independent because the importer uses the latter to hide the cab.
        const bool bPreviousInteriorModeValid = CameraState.bInteriorModeValid;
        const bool bPreviousInteriorMode = CameraState.bIsInterior;
        CameraState.bInteriorModeValid = Camera->TryGetBoolField(
            TEXT("isInterior"),
            CameraState.bIsInterior);

        static bool bLoggedCameraModeState = false;
        static bool bLastLoggedInteriorModeValid = false;
        static bool bLastLoggedInteriorMode = false;
        if (!bLoggedCameraModeState ||
            bLastLoggedInteriorModeValid != CameraState.bInteriorModeValid ||
            (CameraState.bInteriorModeValid &&
                bLastLoggedInteriorMode != CameraState.bIsInterior))
        {
            UE_LOG(
                LogTemp,
                Warning,
                TEXT("[OpenBVE Camera Mode] ParseValid=%s | IsInterior=%s | PreviousValid=%s | PreviousInterior=%s | CameraXYZ=(%.3f, %.3f, %.3f)"),
                CameraState.bInteriorModeValid ? TEXT("true") : TEXT("false"),
                CameraState.bIsInterior ? TEXT("true") : TEXT("false"),
                bPreviousInteriorModeValid ? TEXT("true") : TEXT("false"),
                bPreviousInteriorMode ? TEXT("true") : TEXT("false"),
                CameraState.X,
                CameraState.Y,
                CameraState.Z);
            bLoggedCameraModeState = true;
            bLastLoggedInteriorModeValid = CameraState.bInteriorModeValid;
            bLastLoggedInteriorMode = CameraState.bIsInterior;
        }

        CameraStateValid = true;
    }
    else
    {
        if (bLogStateResponseDiagnostic)
        {
            UE_LOG(
                LogTemp,
                Warning,
                TEXT("[OpenBVE State IPC Diagnostic] Camera field is missing, null, or not a JSON object."));
        }
    }

    // ============================================================
    // Continue parsing existing simulation state
    // ============================================================

    State->TryGetBoolField(
        TEXT("SimulationLoaded"),
        SimulationLoaded
    );

    double NumberValue = 0.0;

    if (State->TryGetNumberField(
        TEXT("speed"),
        NumberValue))
    {
        SpeedMetersPerSecond = static_cast<float>(NumberValue);
    }

    if (State->TryGetNumberField(
        TEXT("trackPositionMeters"),
        NumberValue))
    {
        TrackPositionMeters = static_cast<float>(NumberValue);
    }
    State->TryGetNumberField(TEXT("trackIndex"), TrackIndex);

    State->TryGetNumberField(TEXT("worldX"), WorldX);
    State->TryGetNumberField(TEXT("worldY"), WorldY);
    State->TryGetNumberField(TEXT("worldZ"), WorldZ);

    State->TryGetNumberField(TEXT("directionX"), DirectionX);
    State->TryGetNumberField(TEXT("directionY"), DirectionY);
    State->TryGetNumberField(TEXT("directionZ"), DirectionZ);
    
    State->TryGetNumberField(TEXT("upX"), UpX);
    State->TryGetNumberField(TEXT("upY"), UpY);
    State->TryGetNumberField(TEXT("upZ"), UpZ);

    UE_LOG(LogTemp, Verbose,
        TEXT("[OpenBVE IPC] World Position: X=%.3f Y=%.3f Z=%.3f | Track=%d"),
        WorldX, WorldY, WorldZ, TrackIndex);

    UE_LOG(LogTemp, Verbose,
        TEXT("[OpenBVE IPC] Direction: X=%.3f Y=%.3f Z=%.3f"),
        DirectionX, DirectionY, DirectionZ);

    if (State->TryGetNumberField(
        TEXT("powerNotch"),
        NumberValue))
    {
        PowerNotch = static_cast<int32>(NumberValue);
    }

    if (State->TryGetNumberField(
        TEXT("brakeNotch"),
        NumberValue))
    {
        BrakeNotch = static_cast<int32>(NumberValue);
    }

    if (State->TryGetNumberField(
        TEXT("reverserPosition"),
        NumberValue))
    {
        Reverser = static_cast<int32>(NumberValue);
    }

    if (State->TryGetNumberField(
        TEXT("Sequence"),
        NumberValue))
    {
        Sequence = static_cast<int32>(NumberValue);
    }



    State->TryGetStringField(
        TEXT("Status"),
        SimulationStatus
    );

    // Parse individual car states
    Cars.Reset();

    const TArray<TSharedPtr<FJsonValue>>* CarArray = nullptr;

    if (State->TryGetArrayField(TEXT("cars"), CarArray) && CarArray)
    {
        for (const TSharedPtr<FJsonValue>& CarValue : *CarArray)
        {
            if (!CarValue.IsValid())
            {
                continue;
            }

            TSharedPtr<FJsonObject> CarObject = CarValue->AsObject();

            if (!CarObject.IsValid())
            {
                continue;
            }

            FOpenBVECarState CarState;
            double Value = 0.0;

            if (CarObject->TryGetNumberField(TEXT("Index"), Value))
                CarState.Index = static_cast<int32>(Value);

            CarObject->TryGetNumberField(TEXT("TrackPosition"), CarState.TrackPosition);

            CarObject->TryGetNumberField(TEXT("worldX"), CarState.WorldX);
            CarObject->TryGetNumberField(TEXT("worldY"), CarState.WorldY);
            CarObject->TryGetNumberField(TEXT("worldZ"), CarState.WorldZ);

            CarObject->TryGetNumberField(TEXT("directionX"), CarState.DirectionX);
            CarObject->TryGetNumberField(TEXT("directionY"), CarState.DirectionY);
            CarObject->TryGetNumberField(TEXT("directionZ"), CarState.DirectionZ);

            CarObject->TryGetNumberField(TEXT("upX"), CarState.UpX);
            CarObject->TryGetNumberField(TEXT("upY"), CarState.UpY);
            CarObject->TryGetNumberField(TEXT("upZ"), CarState.UpZ);

            CarObject->TryGetNumberField(TEXT("SideX"), CarState.SideX);
            CarObject->TryGetNumberField(TEXT("SideY"), CarState.SideY);
            CarObject->TryGetNumberField(TEXT("SideZ"), CarState.SideZ);

            Cars.Add(CarState);
        }
    }

    UE_LOG(
        LogTemp,
        Verbose,
        TEXT("[OpenBVE] Parsed %d car states"),
        Cars.Num()
    );

    // ============================================================
// Parse headlight states
// ============================================================

    const TArray<TSharedPtr<FJsonValue>>* HeadlightArray = nullptr;

    // Only replace the existing array when the response actually
    // contains the headlights field. An explicit empty array clears it.
    if (State->TryGetArrayField(TEXT("headlights"), HeadlightArray)
        && HeadlightArray)
    {
        Headlights.Reset();

        for (const TSharedPtr<FJsonValue>& HeadlightValue : *HeadlightArray)
        {
            if (!HeadlightValue.IsValid())
            {
                continue;
            }

            const TSharedPtr<FJsonObject> HeadlightObject =
                HeadlightValue->AsObject();

            if (!HeadlightObject.IsValid())
            {
                continue;
            }

            FOpenBVEHeadlightState Headlight;
            double Number = 0.0;

            if (HeadlightObject->TryGetNumberField(TEXT("id"), Number))
                Headlight.Id = static_cast<int32>(Number);

            if (HeadlightObject->TryGetNumberField(TEXT("carIndex"), Number))
                Headlight.CarIndex = static_cast<int32>(Number);

            HeadlightObject->TryGetNumberField(TEXT("x"), Headlight.X);
            HeadlightObject->TryGetNumberField(TEXT("y"), Headlight.Y);
            HeadlightObject->TryGetNumberField(TEXT("z"), Headlight.Z);

            HeadlightObject->TryGetNumberField(TEXT("pitch"), Headlight.Pitch);
            HeadlightObject->TryGetNumberField(
                TEXT("planarRotation"), Headlight.PlanarRotation);

            if (HeadlightObject->TryGetNumberField(TEXT("red"), Number))
                Headlight.Red = static_cast<int32>(Number);

            if (HeadlightObject->TryGetNumberField(TEXT("green"), Number))
                Headlight.Green = static_cast<int32>(Number);

            if (HeadlightObject->TryGetNumberField(TEXT("blue"), Number))
                Headlight.Blue = static_cast<int32>(Number);

            HeadlightObject->TryGetNumberField(
                TEXT("brightness"), Headlight.Brightness);

            HeadlightObject->TryGetNumberField(
                TEXT("coneAngle"), Headlight.ConeAngle);

            HeadlightObject->TryGetNumberField(
                TEXT("attenuationRadius"), Headlight.AttenuationRadius);

            HeadlightObject->TryGetNumberField(
                TEXT("value"), Headlight.Value);

            Headlights.Add(Headlight);
        }

        UE_LOG(
            LogTemp,
            Display,
            TEXT("[OpenBVE Headlights] Parsed %d headlight definitions"),
            Headlights.Num()
        );
    }

    return true;
}