#pragma once

#include "CoreMinimal.h"
#include "Dom/JsonObject.h"
#include "Misc/Base64.h"
#include "Misc/ScopeLock.h"

// Mesh geometry received in binary alongside the JSON, by meshId. The IPC threads
// add to it; the importer reads it on the game thread when it builds a mesh.
namespace OpenBVEMeshStore
{
    inline FCriticalSection& Lock()
    {
        static FCriticalSection Value;
        return Value;
    }

    inline TMap<int32, TSharedPtr<const TArray<uint8>, ESPMode::ThreadSafe>>& Meshes()
    {
        static TMap<int32, TSharedPtr<const TArray<uint8>, ESPMode::ThreadSafe>> Value;
        return Value;
    }

    // A later definition replaces an earlier one, as meshIds restart with a new session.
    inline void Put(int32 MeshId, const uint8* Data, int32 Size)
    {
        TSharedPtr<const TArray<uint8>, ESPMode::ThreadSafe> Copy =
            MakeShared<TArray<uint8>, ESPMode::ThreadSafe>(Data, Size);
        FScopeLock Scope(&Lock());
        Meshes().Add(MeshId, Copy);
    }

    inline TSharedPtr<const TArray<uint8>, ESPMode::ThreadSafe> Find(int32 MeshId)
    {
        FScopeLock Scope(&Lock());
        return Meshes().FindRef(MeshId);
    }

    // Reads little-endian values and never runs past the end of the data.
    struct FReader
    {
        const uint8* Data;
        int32 Size;
        int32 Offset = 0;
        bool bOk = true;

        FReader(const uint8* InData, int32 InSize) : Data(InData), Size(InSize) {}

        template <typename T>
        T Read()
        {
            T Value{};
            if (bOk && Offset + static_cast<int32>(sizeof(T)) <= Size)
            {
                FMemory::Memcpy(&Value, Data + Offset, sizeof(T));
                Offset += sizeof(T);
            }
            else
            {
                bOk = false;
            }
            return Value;
        }

        // A count of items, each at least ItemBytes long; zero if it cannot be right.
        int32 ReadCount(int32 ItemBytes)
        {
            const int32 Count = Read<int32>();
            if (!bOk || Count < 0 || Count > (Size - Offset) / ItemBytes)
            {
                bOk = false;
                return 0;
            }
            return Count;
        }
    };

    // Turns each snapshot's binary "instanceData" back into the "instances" array
    // the importer reads. Safe on the background thread that parses the JSON.
    inline void ExpandInstances(const TSharedPtr<FJsonObject>& Root)
    {
        if (!Root.IsValid())
        {
            return;
        }
        for (const TCHAR* Key : { TEXT("staticObjects"), TEXT("trainObjects"), TEXT("dynamicObjects") })
        {
            const TSharedPtr<FJsonObject>* Snapshot = nullptr;
            FString Encoded;
            TArray<uint8> Bytes;
            if (!Root->TryGetObjectField(Key, Snapshot) ||
                !(*Snapshot)->TryGetStringField(TEXT("instanceData"), Encoded) ||
                !FBase64::Decode(Encoded, Bytes))
            {
                continue;
            }

            FReader Reader(Bytes.GetData(), Bytes.Num());
            const int32 Count = Reader.ReadCount(129);
            TArray<TSharedPtr<FJsonValue>> Instances;
            Instances.Reserve(Count);

            auto Numbers = [&Reader](int32 Length)
            {
                TArray<TSharedPtr<FJsonValue>> Values;
                Values.Reserve(Length);
                for (int32 i = 0; i < Length; ++i)
                {
                    Values.Add(MakeShared<FJsonValueNumber>(Reader.Read<double>()));
                }
                return Values;
            };

            for (int32 Index = 0; Index < Count && Reader.bOk; ++Index)
            {
                TSharedRef<FJsonObject> Instance = MakeShared<FJsonObject>();
                Instance->SetNumberField(TEXT("instanceId"), Reader.Read<int32>());
                Instance->SetNumberField(TEXT("meshId"), Reader.Read<int32>());
                Instance->SetNumberField(TEXT("carIndex"), Reader.Read<int32>());
                Instance->SetNumberField(TEXT("daytimeNighttimeBlend"), Reader.Read<int32>());
                const uint8 Flags = Reader.Read<uint8>();
                Instance->SetBoolField(TEXT("isInterior"), (Flags & 1) != 0);
                Instance->SetArrayField(TEXT("worldPosition"), Numbers(3));

                double Matrix[16];
                for (double& Value : Matrix)
                {
                    Value = Reader.Read<float>();
                }
                for (int32 i = 12; i < 15; ++i)
                {
                    Matrix[i] = Reader.Read<double>();
                }
                TArray<TSharedPtr<FJsonValue>> MatrixValues;
                MatrixValues.Reserve(16);
                for (const double Value : Matrix)
                {
                    MatrixValues.Add(MakeShared<FJsonValueNumber>(Value));
                }
                Instance->SetArrayField(TEXT("modelMatrix"), MatrixValues);

                if (Flags & 2) { Instance->SetArrayField(TEXT("animatedRotationMatrix"), Numbers(16)); }
                if (Flags & 4) { Instance->SetArrayField(TEXT("animatedRotationXMatrix"), Numbers(16)); }
                if (Flags & 8) { Instance->SetArrayField(TEXT("animatedRotationXDirection"), Numbers(3)); }
                if (Flags & 16) { Instance->SetArrayField(TEXT("textureOffset"), Numbers(2)); }

                if (Reader.bOk)
                {
                    Instances.Add(MakeShared<FJsonValueObject>(Instance));
                }
            }

            if (!Reader.bOk)
            {
                UE_LOG(LogTemp, Error, TEXT("[OpenBVE IPC] Bad instance data in %s."), Key);
            }
            (*Snapshot)->SetArrayField(TEXT("instances"), Instances);
            (*Snapshot)->RemoveField(TEXT("instanceData"));
        }
    }
}
