#include "OpenBVEIpcActor.h"

#include "Dom/JsonObject.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"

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
                    FPlatformProcess::Sleep(0.5f);
                    continue;
                }
            }

            const double Start = FPlatformTime::Seconds();
            FString Response;
            if (!Exchange(Pipe, Response))
            {
                CloseHandle(Pipe);
                Pipe = INVALID_HANDLE_VALUE;
                FPlatformProcess::Sleep(0.1f);
                continue;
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
        const double Deadline = FPlatformTime::Seconds() + 15.0;
        while (!bStop && FPlatformTime::Seconds() < Deadline)
        {
            DWORD Available = 0;
            if (!PeekNamedPipe(Pipe, nullptr, 0, nullptr, &Available, nullptr))
            {
                return false;
            }
            if (Available == 0)
            {
                FPlatformProcess::Sleep(0.001f);
                continue;
            }
            char Buffer[16 * 1024];
            DWORD Read = 0;
            if (!ReadFile(Pipe, Buffer, FMath::Min<DWORD>(Available, sizeof(Buffer)), &Read, nullptr) || Read == 0)
            {
                return false;
            }
            Bytes.Append(Buffer, Read);
            if (Bytes.Last() == '\n')
            {
                Bytes.Add('\0');
                OutResponse = UTF8_TO_TCHAR(Bytes.GetData());
                OutResponse.TrimEndInline();
                return true;
            }
        }
        return false;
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
    std::atomic<bool> bCabPending{ false };
    std::atomic<bool> bTFOPending{ false };


    virtual uint32 Run() override
    {
#if PLATFORM_WINDOWS
        FOpenBVEChannelWorker StateWorker(bStopRequested,
            L"\\\\.\\pipe\\OpenBVE.Unreal.State", "{\"type\":\"getTrainState\"}\n", TEXT("getTrainState"), 0.008,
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

        FOpenBVEChannelWorker TFOWorker(bStopRequested,
            L"\\\\.\\pipe\\OpenBVE.Unreal.TFO", "{\"type\":\"getTFOObjectSnapshot\"}\n",
            TEXT("getTFOObjectSnapshot"), 1.0 / 60.0,
            [this]() { return bInitialSnapshotLoadingComplete.load(std::memory_order_acquire) && !bTFOPending; },
            [this](FString&& Response)
            {
                bTFOPending = true;
                TFOObjectSnapshotQueue.Enqueue(MakeShared<FString, ESPMode::ThreadSafe>(MoveTemp(Response)));
            });
        TUniquePtr<FRunnableThread> TFOThread(
            FRunnableThread::Create(&TFOWorker, TEXT("OpenBVETFOWorker")));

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
                        const double StateDeadline =
                            FPlatformTime::Seconds() + 10.0;
                        while (!bStopRequested &&
                            FPlatformTime::Seconds() < StateDeadline)
                        {
                            DWORD Available = 0;
                            if (!PeekNamedPipe(StatePipe, nullptr, 0, nullptr,
                                &Available, nullptr))
                            {
                                break;
                            }
                            if (Available == 0)
                            {
                                FPlatformProcess::Sleep(0.001f);
                                continue;
                            }

                            char Buffer[16 * 1024];
                            DWORD BytesRead = 0;
                            if (!ReadFile(StatePipe, Buffer,
                                FMath::Min<DWORD>(Available, sizeof(Buffer)),
                                &BytesRead, nullptr) || BytesRead == 0)
                            {
                                break;
                            }

                            StateBytes.Append(Buffer, BytesRead);
                            if (StateBytes.Last() == '\n')
                            {
                                StateBytes.Add('\0');
                                StateResponse = UTF8_TO_TCHAR(StateBytes.GetData());
                                StateResponse.TrimEndInline();
                                bStateRequestSucceeded = true;
                                break;
                            }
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

    bool DequeueCabObjectSnapshot(TSharedPtr<FString, ESPMode::ThreadSafe>& OutResponse)
    {
        return CabObjectSnapshotQueue.Dequeue(OutResponse);
    }

    bool DequeueTFOObjectSnapshot(TSharedPtr<FString, ESPMode::ThreadSafe>& OutResponse)
    {
        return TFOObjectSnapshotQueue.Dequeue(OutResponse);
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
    TQueue<TSharedPtr<FString, ESPMode::ThreadSafe>, EQueueMode::Mpsc> CabObjectSnapshotQueue;
    TQueue<TSharedPtr<FString, ESPMode::ThreadSafe>, EQueueMode::Mpsc> TFOObjectSnapshotQueue;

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
        Response.Reserve(64 * 1024);

        // Snapshot responses can be large, but an incomplete response must not
        // block the sole IPC worker indefinitely.
        constexpr int32 MaxResponseBytes = 64 * 1024 * 1024;
        const double ResponseStartSeconds = FPlatformTime::Seconds();
        bool bReceivedNewline = false;
        bool bTimedOut = false;
        bool bPipeError = false;

        while (!bStopRequested && Response.Num() < MaxResponseBytes)
        {
            if (FPlatformTime::Seconds() - ResponseStartSeconds >= ResponseTimeoutSeconds)
            {
                bTimedOut = true;
                break;
            }

            DWORD AvailableBytes = 0;

            BOOL PeekResult = PeekNamedPipe(
                PipeHandle,
                nullptr,
                0,
                nullptr,
                &AvailableBytes,
                nullptr
            );

            if (!PeekResult)
            {
                const DWORD ErrorCode = GetLastError();
                if (!bStopRequested)
                {
                    UE_LOG(LogTemp, Error,
                        TEXT("[OpenBVE IPC] PeekNamedPipe failed. Error: %lu | Received bytes: %d"),
                        ErrorCode, Response.Num());
                }
                bPipeError = true;
                break;
            }

            if (AvailableBytes == 0)
            {
                if (FPlatformTime::Seconds() - ResponseStartSeconds >= ResponseTimeoutSeconds)
                {
                    bTimedOut = true;
                    break;
                }
                // Yield only while a response is arriving; a timed sleep can be much longer than 1 ms.
                FPlatformProcess::Sleep(Response.Num() > 0 ? 0.0f : 0.001f);
                continue;
            }

            char Buffer[64 * 1024];

            const DWORD RemainingBytes =
                static_cast<DWORD>(MaxResponseBytes - Response.Num());

            const DWORD BytesToRead =
                FMath::Min(
                    AvailableBytes,
                    FMath::Min(
                        static_cast<DWORD>(sizeof(Buffer)),
                        RemainingBytes
                    )
                );

            DWORD BytesRead = 0;

            BOOL ReadResult = ReadFile(
                PipeHandle,
                Buffer,
                BytesToRead,
                &BytesRead,
                nullptr
            );

            if (!ReadResult || BytesRead == 0)
            {
                const DWORD ErrorCode = GetLastError();
                if (!bStopRequested)
                {
                    UE_LOG(LogTemp, Error,
                        TEXT("[OpenBVE IPC] ReadFile failed. Error: %lu | Received bytes: %d"),
                        ErrorCode, Response.Num());
                }
                bPipeError = true;
                break;
            }

            int32 NewlineIndex = INDEX_NONE;

            for (DWORD i = 0; i < BytesRead; i++)
            {
                if (Buffer[i] == '\n')
                {
                    NewlineIndex = static_cast<int32>(i);
                    break;
                }
            }

            const int32 BytesToAppend =
                NewlineIndex == INDEX_NONE
                ? static_cast<int32>(BytesRead)
                : NewlineIndex;

            Response.Append(Buffer, BytesToAppend);

            if (NewlineIndex != INDEX_NONE)
            {
                bReceivedNewline = true;
                break;
            }
        }
        if (bStopRequested)
        {
            // Intentional shutdown is not a transport failure.
            return false;
        }

        if (!bReceivedNewline)
        {
            if (bTimedOut)
            {
                UE_LOG(LogTemp, Error,
                    TEXT("[OpenBVE IPC] Response timeout after %.1f seconds. Bytes received: %d | Request: %s"),
                    ResponseTimeoutSeconds, Response.Num(), UTF8_TO_TCHAR(Request));
            }
            else if (!bPipeError)
            {
                UE_LOG(LogTemp, Error,
                    TEXT("[OpenBVE IPC] Response exceeded %d-byte limit without newline."),
                    MaxResponseBytes);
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

    bool bNewDynamic = false;
    bool bNewTFO = false;
    TSharedPtr<FString, ESPMode::ThreadSafe> DynamicSnapshotResponse;
    while (Worker->DequeueDynamicObjectSnapshot(DynamicSnapshotResponse))
    {
        DynamicObjectSnapshotCharacters += DynamicSnapshotResponse.IsValid() ? DynamicSnapshotResponse->Len() : 0;
        LatestDynamicObjectSnapshotJson = MoveTemp(DynamicSnapshotResponse);
        bNewDynamic = true;
        ++SnapshotHandoffs;
    }
    TSharedPtr<FString, ESPMode::ThreadSafe> TFOSnapshotResponse;
    while (Worker->DequeueTFOObjectSnapshot(TFOSnapshotResponse))
    {
        SnapshotCharactersHandedOff += TFOSnapshotResponse.IsValid() ? TFOSnapshotResponse->Len() : 0;
        LatestTFOObjectSnapshotJson = MoveTemp(TFOSnapshotResponse);
        bNewTFO = true;
        ++SnapshotHandoffs;
    }
    if (bNewDynamic || bNewTFO) PublishMergedDynamicAndTFOSnapshot(bNewDynamic, bNewTFO);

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
    if (!LatestDynamicObjectSnapshotJson.IsValid() && !LatestTFOObjectSnapshotJson.IsValid()) return;
    TSharedPtr<FJsonObject> DynamicRoot;
    TSharedPtr<FJsonObject> TFORoot;
    auto ParseRoot = [](const TSharedPtr<FString, ESPMode::ThreadSafe>& Json, TSharedPtr<FJsonObject>& Out)
    {
        if (!Json.IsValid() || Json->IsEmpty()) return false;
        TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(*Json);
        return FJsonSerializer::Deserialize(Reader, Out) && Out.IsValid();
    };
    if (LatestDynamicObjectSnapshotJson.IsValid() && !ParseRoot(LatestDynamicObjectSnapshotJson, DynamicRoot)) return;
    if (LatestTFOObjectSnapshotJson.IsValid() && !ParseRoot(LatestTFOObjectSnapshotJson, TFORoot)) return;
    if (DynamicRoot.IsValid() && TFORoot.IsValid())
    {
        FString DynamicSession, TFOSession;
        DynamicRoot->TryGetStringField(TEXT("sessionId"), DynamicSession);
        TFORoot->TryGetStringField(TEXT("sessionId"), TFOSession);
        double DynamicGeneration = 0.0, TFOGeneration = 0.0;
        const bool bHasDynamicGeneration = DynamicRoot->TryGetNumberField(TEXT("sessionGeneration"), DynamicGeneration);
        const bool bHasTFOGeneration = TFORoot->TryGetNumberField(TEXT("sessionGeneration"), TFOGeneration);
        const bool bDifferentSession =
            (!DynamicSession.IsEmpty() && !TFOSession.IsEmpty() && DynamicSession != TFOSession) ||
            (bHasDynamicGeneration && bHasTFOGeneration && DynamicGeneration != TFOGeneration);
        if (bDifferentSession)
        {
            if (bNewDynamic && bNewTFO)
            {
                LatestDynamicObjectSnapshotJson.Reset();
                LatestTFOObjectSnapshotJson.Reset();
                if (Worker)
                {
                    Worker->bDynamicPending.store(false, std::memory_order_release);
                    Worker->bTFOPending.store(false, std::memory_order_release);
                }
                return;
            }
            if (bNewDynamic)
            {
                LatestTFOObjectSnapshotJson.Reset();
                TFORoot.Reset();
            }
            else if (bNewTFO)
            {
                LatestDynamicObjectSnapshotJson.Reset();
                DynamicRoot.Reset();
            }
        }
    }
    if (!DynamicRoot.IsValid())
    {
        DynamicRoot = TFORoot;
        TFORoot.Reset();
    }
    if (!DynamicRoot.IsValid()) return;
    TSharedPtr<FJsonObject> DynamicObjects = DynamicRoot->GetObjectField(TEXT("dynamicObjects"));
    if (!DynamicObjects.IsValid()) return;
    if (TFORoot.IsValid())
    {
        TSharedPtr<FJsonObject> TFOObjects = TFORoot->GetObjectField(TEXT("dynamicObjects"));
        if (TFOObjects.IsValid())
        {
            const TCHAR* Fields[] = { TEXT("meshDefinitions"), TEXT("instances"), TEXT("activeInstanceIds") };
            for (const TCHAR* Field : Fields)
            {
                const TArray<TSharedPtr<FJsonValue>>* A = nullptr;
                const TArray<TSharedPtr<FJsonValue>>* B = nullptr;
                TArray<TSharedPtr<FJsonValue>> Combined;
                if (DynamicObjects->TryGetArrayField(Field, A) && A) Combined = *A;
                if (TFOObjects->TryGetArrayField(Field, B) && B)
                {
                    TSet<int64> Seen;
                    const bool bMesh = FCString::Strcmp(Field, TEXT("meshDefinitions")) == 0;
                    const bool bIds = FCString::Strcmp(Field, TEXT("activeInstanceIds")) == 0;
                    for (const auto& V : Combined)
                    {
                        if (!V.IsValid()) continue;
                        if (bIds) Seen.Add(static_cast<int64>(V->AsNumber()));
                        else if (bMesh && V->Type == EJson::Object)
                        {
                            double Id = -1; V->AsObject()->TryGetNumberField(TEXT("meshId"), Id); Seen.Add(static_cast<int64>(Id));
                        }
                    }
                    TArray<TSharedPtr<FJsonValue>> IncomingValues;
                    for (const auto& V : *B)
                    {
                        if (!V.IsValid()) continue;
                        if (bIds)
                        {
                            int64 Id = static_cast<int64>(V->AsNumber());
                            if (!Seen.Contains(Id)) { IncomingValues.Add(V); Seen.Add(Id); }
                        }
                        else if (bMesh && V->Type == EJson::Object)
                        {
                            double IdValue = -1; V->AsObject()->TryGetNumberField(TEXT("meshId"), IdValue);
                            int64 Id = static_cast<int64>(IdValue);
                            if (!Seen.Contains(Id)) { IncomingValues.Add(V); Seen.Add(Id); }
                        }
                        else IncomingValues.Add(V);
                    }
                    if (FCString::Strcmp(Field, TEXT("instances")) == 0)
                    {
                        // Import TFO components first; ordinary dynamic scenery follows.
                        IncomingValues.Append(Combined);
                        Combined = MoveTemp(IncomingValues);
                    }
                    else
                    {
                        Combined.Append(IncomingValues);
                    }
                }
                DynamicObjects->SetArrayField(Field, Combined);
            }
            const TArray<TSharedPtr<FJsonValue>>* CarTransforms = nullptr;
            if (TFOObjects->TryGetArrayField(TEXT("carTransforms"), CarTransforms) && CarTransforms)
                DynamicObjects->SetArrayField(TEXT("carTransforms"), *CarTransforms);
        }
    }
    FString Merged;
    TSharedRef<TJsonWriter<>> Writer = TJsonWriterFactory<>::Create(&Merged);
    if (!FJsonSerializer::Serialize(DynamicRoot.ToSharedRef(), Writer)) return;
    DynamicObjectSnapshotJson = MakeShared<FString, ESPMode::ThreadSafe>(MoveTemp(Merged));
    DynamicObjectSnapshotReceived = true;
    ++DynamicObjectSnapshotRevision;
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
        Worker->bTFOPending.store(false, std::memory_order_release);
    }
    else
    {
        Worker->bStaticPending.store(false, std::memory_order_release);
    }

    UE_LOG(LogTemp, Verbose,
        TEXT("[OpenBVE IPC] %s snapshot import completed; next refresh may be requested."),
        bCabSnapshot ? TEXT("Cab") : (bTrainSnapshot ? TEXT("Train") :
            (bDynamicSnapshot ? TEXT("Dynamic") : TEXT("Scenery"))));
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

    if (ResponseType != TEXT("trainState")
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