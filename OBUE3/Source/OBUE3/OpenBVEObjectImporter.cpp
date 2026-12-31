#include "OpenBVEObjectImporter.h"

#include "OpenBVEIpcActor.h"
#include "OpenBVECameraActor.h"
#include "OpenBVETrainActor.h"
#include "EngineUtils.h"
#include "GameFramework/PlayerController.h"
#include "ProceduralMeshComponent.h"
#include "ProceduralMeshConversion.h"
#include "Components/InstancedStaticMeshComponent.h"
#include "Engine/StaticMesh.h"
#include "Materials/Material.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Dom/JsonObject.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Components/SceneComponent.h"
#include "Misc/Base64.h"
#include "Engine/Texture2D.h"
#include "IImageWrapper.h"
#include "IImageWrapperModule.h"
#include "Misc/FileHelper.h"
#include "Modules/ModuleManager.h"
#include "Misc/Paths.h"
#include "HAL/PlatformTime.h"
#include "Async/Async.h"
#include "Math/RotationMatrix.h"
#include "Math/ScaleMatrix.h"
#include "Camera/PlayerCameraManager.h"
#include "Components/LightComponent.h"
#include "Engine/DirectionalLight.h"
#include "Engine/SkyLight.h"
#include "Components/SkyLightComponent.h"

namespace
{
    struct FOpenBVESectionBuildData
    {
        TArray<FVector> Vertices;
        TArray<int32> Triangles;
        TArray<FVector> Normals;
        TArray<FVector2D> UVs;
        TArray<FProcMeshTangent> Tangents;
        TArray<FColor> Colors;
    };

    static bool ValidateProcMeshSection(
        const FOpenBVESectionBuildData& Section,
        FString& OutReason)
    {
        const int32 VertexCount = Section.Vertices.Num();
        if (VertexCount == 0)
        {
            OutReason = TEXT("no vertices");
            return false;
        }
        if (Section.Triangles.Num() < 3 || Section.Triangles.Num() % 3 != 0)
        {
            OutReason = FString::Printf(TEXT("invalid triangle count %d"), Section.Triangles.Num());
            return false;
        }

        const auto OptionalArrayMatches = [VertexCount](int32 Count)
        {
            return Count == 0 || Count == VertexCount;
        };
        if (!OptionalArrayMatches(Section.Normals.Num()) ||
            !OptionalArrayMatches(Section.UVs.Num()) ||
            !OptionalArrayMatches(Section.Colors.Num()) ||
            !OptionalArrayMatches(Section.Tangents.Num()))
        {
            OutReason = FString::Printf(
                TEXT("attribute length mismatch: V=%d N=%d UV=%d C=%d T=%d"),
                VertexCount, Section.Normals.Num(), Section.UVs.Num(),
                Section.Colors.Num(), Section.Tangents.Num());
            return false;
        }

        for (int32 VertexIndex = 0; VertexIndex < VertexCount; ++VertexIndex)
        {
            if (Section.Vertices[VertexIndex].ContainsNaN())
            {
                OutReason = FString::Printf(TEXT("vertex %d contains NaN/Inf"), VertexIndex);
                return false;
            }
            if (Section.Normals.IsValidIndex(VertexIndex) &&
                Section.Normals[VertexIndex].ContainsNaN())
            {
                OutReason = FString::Printf(TEXT("normal %d contains NaN/Inf"), VertexIndex);
                return false;
            }
            if (Section.UVs.IsValidIndex(VertexIndex) &&
                Section.UVs[VertexIndex].ContainsNaN())
            {
                OutReason = FString::Printf(TEXT("UV %d contains NaN/Inf"), VertexIndex);
                return false;
            }
            if (Section.Tangents.IsValidIndex(VertexIndex) &&
                Section.Tangents[VertexIndex].TangentX.ContainsNaN())
            {
                OutReason = FString::Printf(TEXT("tangent %d contains NaN/Inf"), VertexIndex);
                return false;
            }
        }

        for (int32 TriangleIndex = 0; TriangleIndex < Section.Triangles.Num(); ++TriangleIndex)
        {
            const int32 VertexIndex = Section.Triangles[TriangleIndex];
            if (VertexIndex < 0 || VertexIndex >= VertexCount)
            {
                OutReason = FString::Printf(
                    TEXT("triangle index %d references vertex %d (vertex count %d)"),
                    TriangleIndex, VertexIndex, VertexCount);
                return false;
            }
        }

        return true;
    }

    // OpenBVE car direction/up vectors are not guaranteed to be perfectly
    // orthogonal (and some snapshots can contain a zero/degenerate up vector).
    // FRotationMatrix::MakeFromXZ can then produce a non-unit basis, which
    // triggers FQuat's orthonormal-matrix ensure. Build a valid frame first.
    static FQuat MakeSafeOpenBVERotation(
        const FVector& ForwardInput,
        const FVector& UpInput)
    {
        static bool bLoggedInvalidFrame = false;

        FVector X = ForwardInput.GetSafeNormal();
        bool bInvalidInput = X.IsNearlyZero();
        if (bInvalidInput)
        {
            X = FVector::ForwardVector;
        }

        FVector Z = UpInput - X * FVector::DotProduct(UpInput, X);
        Z = Z.GetSafeNormal();
        if (Z.IsNearlyZero())
        {
            bInvalidInput = true;
            const FVector FallbackAxis =
                FMath::Abs(X.Z) < 0.9
                    ? FVector::UpVector
                    : FVector::RightVector;
            Z = (FallbackAxis -
                X * FVector::DotProduct(FallbackAxis, X)).GetSafeNormal();
        }

        FVector Y = FVector::CrossProduct(Z, X).GetSafeNormal();
        if (Y.IsNearlyZero())
        {
            // Defensive final fallback; X and the selected fallback axis
            // should make this unreachable, but never pass a degenerate
            // matrix into FQuat.
            bInvalidInput = true;
            X = FVector::ForwardVector;
            Y = FVector::RightVector;
            Z = FVector::UpVector;
        }
        else
        {
            Z = FVector::CrossProduct(X, Y).GetSafeNormal();
        }

        if (bInvalidInput && !bLoggedInvalidFrame)
        {
            bLoggedInvalidFrame = true;
            UE_LOG(
                LogTemp,
                Warning,
                TEXT("[OpenBVE Transform] Degenerate car orientation vectors; using an orthonormal fallback. Forward=%s Up=%s"),
                *ForwardInput.ToString(),
                *UpInput.ToString());
        }

        return FRotationMatrix::MakeFromXZ(X, Z).ToQuat();
    }

    static bool ReadNumberArray(
        const TSharedPtr<FJsonObject>& Object,
        const FString& Field,
        TArray<double>& OutValues)
    {
        const TArray<TSharedPtr<FJsonValue>>* Values = nullptr;
        if (!Object.IsValid() || !Object->TryGetArrayField(Field, Values) || !Values)
        {
            return false;
        }

        OutValues.Reset();
        for (const TSharedPtr<FJsonValue>& Value : *Values)
        {
            if (!Value.IsValid() || Value->Type != EJson::Number)
            {
                return false;
            }
            OutValues.Add(Value->AsNumber());
        }
        return true;
    }

    // Reads X-function rotation metadata for diagnostics. The exported
    // ModelMatrix already contains OpenBVE's evaluated interior orientation,
    // including any reversal performed by AnimatedObject.Reverse(true).
    // Use the converted ModelMatrix directly without another inversion or
    // additional basis correction.
    static bool TryAnalyzeInteriorAnimatedRotation(
        const TSharedPtr<FJsonObject>& Instance,
        const FMatrix& SourceMatrix,
        const FMatrix& AxisConversion,
        FMatrix& OutConvertedMatrix,
        bool& bOutRotatesAroundOpenBveX,
        FVector& OutConvertedAnimationAxis,
        float& OutAnimationAngleDegrees,
        FMatrix& OutConvertedAnimatedMatrix,
        FMatrix& OutConvertedFixedMatrix,
        FString& OutFailureReason)
    {
        OutFailureReason.Reset();
        bOutRotatesAroundOpenBveX = false;
        OutConvertedAnimationAxis = FVector::ZeroVector;
        OutAnimationAngleDegrees = 0.0f;
        OutConvertedAnimatedMatrix = FMatrix::Identity;
        OutConvertedFixedMatrix = FMatrix::Identity;

        const TArray<TSharedPtr<FJsonValue>>* AnimatedValues = nullptr;
        if (!Instance.IsValid() ||
            !Instance->TryGetArrayField(
                TEXT("animatedRotationMatrix"),
                AnimatedValues) ||
            AnimatedValues == nullptr)
        {
            OutFailureReason = TEXT("field missing or is not a JSON array");
            return false;
        }

        if (AnimatedValues->Num() < 16)
        {
            OutFailureReason = FString::Printf(
                TEXT("array has %d values; expected at least 16"),
                AnimatedValues->Num());
            return false;
        }

        FMatrix AnimatedSource = FMatrix::Identity;
        for (int32 Row = 0; Row < 4; ++Row)
        {
            for (int32 Column = 0; Column < 4; ++Column)
            {
                const int32 ValueIndex = Row * 4 + Column;
                const TSharedPtr<FJsonValue>& Value = (*AnimatedValues)[ValueIndex];
                if (!Value.IsValid() || Value->Type != EJson::Number)
                {
                    OutFailureReason = FString::Printf(
                        TEXT("array value %d is not numeric"),
                        ValueIndex);
                    return false;
                }

                AnimatedSource.M[Row][Column] = Value->AsNumber();
            }
        }

        // An identity animated matrix means there is no X-function rotation
        // metadata to inspect. The caller will still use the converted
        // ModelMatrix, unchanged.
        constexpr double AnimatedRotationTolerance = 1.0e-6;
        bool bHasAnimatedRotation = false;
        for (int32 Row = 0; Row < 3; ++Row)
        {
            for (int32 Column = 0; Column < 3; ++Column)
            {
                const double Expected = Row == Column ? 1.0 : 0.0;
                if (FMath::Abs(AnimatedSource.M[Row][Column] - Expected) >
                    AnimatedRotationTolerance)
                {
                    bHasAnimatedRotation = true;
                    break;
                }
            }

            if (bHasAnimatedRotation)
            {
                break;
            }
        }

        if (!bHasAnimatedRotation)
        {
            OutFailureReason = TEXT("animated rotation matrix is identity");
            return false;
        }

        // Identify the X-function axis from its own component.
        // Extracting an axis from the combined X*Y*Z matrix would produce
        // an unrelated diagonal axis.
        const TArray<TSharedPtr<FJsonValue>>* AnimatedXValues = nullptr;
        const bool bHasAnimatedXMatrix =
            Instance->TryGetArrayField(
                TEXT("animatedRotationXMatrix"),
                AnimatedXValues) &&
            AnimatedXValues != nullptr &&
            AnimatedXValues->Num() >= 16;

        FMatrix ConvertedAnimatedX = FMatrix::Identity;
        bool bAnimatedXMatrixValid = bHasAnimatedXMatrix;
        if (bAnimatedXMatrixValid)
        {
            FMatrix AnimatedXSource = FMatrix::Identity;
            for (int32 Row = 0; Row < 4 && bAnimatedXMatrixValid; ++Row)
            {
                for (int32 Column = 0; Column < 4; ++Column)
                {
                    const int32 ValueIndex = Row * 4 + Column;
                    const TSharedPtr<FJsonValue>& Value = (*AnimatedXValues)[ValueIndex];
                    if (!Value.IsValid() || Value->Type != EJson::Number)
                    {
                        bAnimatedXMatrixValid = false;
                        OutFailureReason = FString::Printf(
                            TEXT("animatedRotationXMatrix value %d is not numeric"),
                            ValueIndex);
                        break;
                    }

                    AnimatedXSource.M[Row][Column] = Value->AsNumber();
                }
            }

            if (bAnimatedXMatrixValid)
            {
                ConvertedAnimatedX =
                    AxisConversion.GetTransposed() *
                    AnimatedXSource *
                    AxisConversion;
                OutConvertedAnimatedMatrix = ConvertedAnimatedX;

                const FQuat XRotation =
                    FTransform(ConvertedAnimatedX).GetRotation();
                FVector MatrixAxis = FVector::ZeroVector;
                float XAngle = 0.0f;
                XRotation.ToAxisAndAngle(MatrixAxis, XAngle);
                OutAnimationAngleDegrees = FMath::RadiansToDegrees(XAngle);
            }
        }
        else
        {
            OutFailureReason =
                TEXT("animatedRotationXMatrix missing; update the OpenBVE IPC host");
        }

        // The axis is exported independently of the angle, so it remains
        // available even when the X function currently evaluates to zero.
        // OpenBVE-space (X,Y,Z) maps to Unreal (Z,-X,Y).
        TArray<double> XDirection;
        if (ReadNumberArray(
                Instance,
                TEXT("animatedRotationXDirection"),
                XDirection) &&
            XDirection.Num() >= 3)
        {
            OutConvertedAnimationAxis = FVector(
                XDirection[2],
                -XDirection[0],
                XDirection[1]);
            OutConvertedAnimationAxis.Normalize();
        }
        else if (bAnimatedXMatrixValid)
        {
            const FQuat XRotation =
                FTransform(ConvertedAnimatedX).GetRotation();
            FVector MatrixAxis = FVector::ZeroVector;
            float XAngle = 0.0f;
            XRotation.ToAxisAndAngle(MatrixAxis, XAngle);
            if (!MatrixAxis.IsNearlyZero())
            {
                OutConvertedAnimationAxis = MatrixAxis.GetSafeNormal();
            }
        }

        if (!OutConvertedAnimationAxis.IsNearlyZero())
        {
            bOutRotatesAroundOpenBveX =
                FMath::Abs(FVector::DotProduct(
                    OutConvertedAnimationAxis,
                    FVector(0.0, -1.0, 0.0))) > 0.98;
        }

        // ModelMatrix is OpenBVE's evaluated transform. Convert it directly;
        // do not invert any animation component a second time.
        const FMatrix ConvertedFull =
            AxisConversion.GetTransposed() *
            SourceMatrix *
            AxisConversion;
        OutConvertedFixedMatrix = ConvertedFull;
        OutConvertedMatrix = ConvertedFull;

        // Test correction for interior objects animated around OpenBVE X:
        // negate Unreal X and Y basis axes while preserving translation.
        // This is a 180-degree basis correction around Unreal Z.
        if (bOutRotatesAroundOpenBveX)
        {
            for (int32 Row = 0; Row < 3; ++Row)
            {
                // Negate the Unreal X and Y components of each basis vector.
                OutConvertedMatrix.M[Row][0] *= -1.0;
                OutConvertedMatrix.M[Row][1] *= -1.0;
            }

            // The original OpenBVE local Y axis maps to Unreal local Z.
            // Apply a further 180-degree rotation about that local axis:
            // reverse the local X and Y basis vectors, not the position.
            for (int32 Column = 0; Column < 4; ++Column)
            {
                OutConvertedMatrix.M[0][Column] *= -1.0;
                OutConvertedMatrix.M[1][Column] *= -1.0;
            }
        }

        return true;
    }

    static bool ReadNumberArrayValue(
        const TSharedPtr<FJsonValue>& JsonValue,
        TArray<double>& OutValues)
    {
        if (!JsonValue.IsValid() || JsonValue->Type != EJson::Array)
        {
            return false;
        }

        OutValues.Reset();
        for (const TSharedPtr<FJsonValue>& Value : JsonValue->AsArray())
        {
            if (!Value.IsValid() || Value->Type != EJson::Number)
            {
                return false;
            }
            OutValues.Add(Value->AsNumber());
        }
        return true;
    }

    static TSharedPtr<FJsonObject> GetObjectField(
        const TSharedPtr<FJsonObject>& Object,
        const TCHAR* Field)
    {
        const TSharedPtr<FJsonObject>* Found = nullptr;
        if (Object.IsValid() && Object->TryGetObjectField(Field, Found) && Found && Found->IsValid())
        {
            return *Found;
        }
        return nullptr;
    }

    static const TArray<TSharedPtr<FJsonValue>>* GetArrayField(
        const TSharedPtr<FJsonObject>& Object,
        const TCHAR* Field)
    {
        const TArray<TSharedPtr<FJsonValue>>* Found = nullptr;
        if (Object.IsValid())
        {
            Object->TryGetArrayField(Field, Found);
        }
        return Found;
    }

    static FLinearColor ReadMaterialColor(const TSharedPtr<FJsonObject>& Material)
    {
        TArray<double> RGBA;
        if (!ReadNumberArray(Material, TEXT("color"), RGBA) || RGBA.Num() < 3)
        {
            return FLinearColor::White;
        }

        const double R = RGBA[0] / 255.0;
        const double G = RGBA[1] / 255.0;
        const double B = RGBA[2] / 255.0;
        const double A = RGBA.Num() > 3 ? RGBA[3] / 255.0 : 1.0;
        FLinearColor Result(FColor(
            static_cast<uint8>(RGBA[0]),
            static_cast<uint8>(RGBA[1]),
            static_cast<uint8>(RGBA[2])));
        Result.A = A;
        return Result;
    }

    static void AddFaceCorner(
        int32 SourceIndex,
        const TArray<TArray<double>>& SourceVertices,
        const FVector& SourceNormal,
        double UnitScale,
        bool bInvertHorizontalAxis,
        TArray<FVector>& OutVertices,
        TArray<FVector>& OutNormals,
        TArray<FVector2D>& OutUVs,
        TArray<FProcMeshTangent>& OutTangents,
        TArray<FColor>& OutColors)
    {
        if (!SourceVertices.IsValidIndex(SourceIndex) || SourceVertices[SourceIndex].Num() < 3)
        {
            return;
        }

        const TArray<double>& V = SourceVertices[SourceIndex];

        // OpenBVE lateral +X is mapped to Unreal -Y. This changes handedness,
        // so triangle winding is reversed separately when bReverseTriangleWinding is enabled.
        const double UnrealY = bInvertHorizontalAxis ? -V[0] : V[0];
        OutVertices.Add(FVector(V[2], UnrealY, V[1]) * UnitScale);

        const double NormalY = bInvertHorizontalAxis ? -SourceNormal.X : SourceNormal.X;
        FVector N(SourceNormal.Z, NormalY, SourceNormal.Y);
        N.Normalize();
        OutNormals.Add(N);

        OutUVs.Add(FVector2D(
            V.Num() > 3 ? V[3] : 0.0,
            V.Num() > 4 ? V[4] : 0.0));

        OutTangents.Add(FProcMeshTangent(1.0f, 0.0f, 0.0f));
        OutColors.Add(FColor::White);
    }

    static bool LoadImageFileAsRGBA(
        IImageWrapperModule& ImageWrapperModule,
        const FString& FilePath,
        TArray<uint8>& OutPixels,
        int32& OutWidth,
        int32& OutHeight,
        double& OutFileReadMs,
        double& OutImageDecodeMs,
        int64& OutCompressedBytes)
    {
        TArray<uint8> CompressedData;

        const double FileReadStartSeconds = FPlatformTime::Seconds();
        const bool bFileLoaded =
            FFileHelper::LoadFileToArray(CompressedData, *FilePath);
        OutFileReadMs =
            (FPlatformTime::Seconds() - FileReadStartSeconds) * 1000.0;

        if (!bFileLoaded)
        {
            return false;
        }

        OutCompressedBytes = CompressedData.Num();
        const double ImageDecodeStartSeconds = FPlatformTime::Seconds();

        const EImageFormat ImageFormat =
            ImageWrapperModule.DetectImageFormat(
                CompressedData.GetData(),
                CompressedData.Num());

        if (ImageFormat == EImageFormat::Invalid)
        {
            OutImageDecodeMs =
                (FPlatformTime::Seconds() - ImageDecodeStartSeconds) * 1000.0;
            return false;
        }

        TSharedPtr<IImageWrapper> ImageWrapper =
            ImageWrapperModule.CreateImageWrapper(ImageFormat);

        if (!ImageWrapper.IsValid() ||
            !ImageWrapper->SetCompressed(
                CompressedData.GetData(),
                CompressedData.Num()))
        {
            OutImageDecodeMs =
                (FPlatformTime::Seconds() - ImageDecodeStartSeconds) * 1000.0;
            return false;
        }

        OutWidth = ImageWrapper->GetWidth();
        OutHeight = ImageWrapper->GetHeight();

        if (ImageFormat == EImageFormat::BMP)
        {
            if (!ImageWrapper->GetRaw(
                ERGBFormat::BGRA,
                8,
                OutPixels))
            {
                OutImageDecodeMs =
                    (FPlatformTime::Seconds() - ImageDecodeStartSeconds) * 1000.0;
                return false;
            }

            // Convert BGRA to RGBA for Unreal texture creation.
            for (int32 PixelIndex = 0;
                PixelIndex + 3 < OutPixels.Num();
                PixelIndex += 4)
            {
                Swap(
                    OutPixels[PixelIndex],
                    OutPixels[PixelIndex + 2]);
            }

            OutImageDecodeMs =
                (FPlatformTime::Seconds() - ImageDecodeStartSeconds) * 1000.0;
            return true;
        }

        const bool bDecoded = ImageWrapper->GetRaw(
            ERGBFormat::RGBA,
            8,
            OutPixels);
        OutImageDecodeMs =
            (FPlatformTime::Seconds() - ImageDecodeStartSeconds) * 1000.0;
        return bDecoded;
    }
}

AOpenBVEObjectImporter::AOpenBVEObjectImporter()
{
    PrimaryActorTick.bCanEverTick = true;
    PrimaryActorTick.bStartWithTickEnabled = true;
    CompletedTextureDecodeQueue = MakeShared<FOpenBVETextureDecodeQueue, ESPMode::ThreadSafe>();
    CompletedTextureResultsPending =
        MakeShared<FThreadSafeCounter, ESPMode::ThreadSafe>();

    USceneComponent* SceneRoot = CreateDefaultSubobject<USceneComponent>(TEXT("SceneRoot"));
    SetRootComponent(SceneRoot);
}

void AOpenBVEObjectImporter::BeginPlay()
{
    Super::BeginPlay();

    const FString DiagnosticFilePath = FPaths::Combine(
        FPaths::ProjectSavedDir(), TEXT("Logs"), TEXT("OpenBVEBackgroundDiagnostics.log"));
    IFileManager::Get().MakeDirectory(*FPaths::GetPath(DiagnosticFilePath), true);
    FFileHelper::SaveStringToFile(
        FString::Printf(TEXT("[%s] Background diagnostics started.\n"), *FDateTime::Now().ToString()),
        *DiagnosticFilePath,
        FFileHelper::EEncodingOptions::ForceUTF8);
}

void AOpenBVEObjectImporter::AppendBackgroundDiagnostic(const FString& Message) const
{
    const FString DiagnosticFilePath = FPaths::Combine(
        FPaths::ProjectSavedDir(), TEXT("Logs"), TEXT("OpenBVEBackgroundDiagnostics.log"));
    IFileManager::Get().MakeDirectory(*FPaths::GetPath(DiagnosticFilePath), true);
    const FString Line = FString::Printf(
        TEXT("[%s] %s\n"), *FDateTime::Now().ToString(), *Message);
    FFileHelper::SaveStringToFile(
        Line,
        *DiagnosticFilePath,
        FFileHelper::EEncodingOptions::ForceUTF8,
        &IFileManager::Get(),
        FILEWRITE_Append | FILEWRITE_AllowRead);
}

bool AOpenBVEObjectImporter::IsCarAnchor(const USceneComponent* Parent) const
{
    for (const auto& Pair : CarAnchors)
    {
        if (Pair.Value.Get() == Parent)
        {
            return true;
        }
    }
    return false;
}

void AOpenBVEObjectImporter::ApplyEnvironment(const TSharedPtr<FJsonObject>& Environment)
{
    const TArray<TSharedPtr<FJsonValue>>* Direction = nullptr;
    const TArray<TSharedPtr<FJsonValue>>* Color = nullptr;
    if (Environment->TryGetArrayField(TEXT("lightDirection"), Direction) && Direction->Num() == 3 &&
        Environment->TryGetArrayField(TEXT("lightColor"), Color) && Color->Num() == 3)
    {
        if (!IsValid(RouteLight))
        {
            
            // Reuse the level's sun so there are not two. Do not mistake the
            // separately assigned fill light for the route-controlled sun.
            for (TActorIterator<ADirectionalLight> Existing(GetWorld()); Existing; ++Existing)
            {
                if (*Existing != RouteFillLight)
                {
                    RouteLight = *Existing;
                    break;
                }
            }
            if (!IsValid(RouteLight))
            {
                RouteLight = GetWorld()->SpawnActor<ADirectionalLight>();
            }
        }
        const FVector ToSun = ConvertOpenBVENormal(FVector(
            (*Direction)[0]->AsNumber(), (*Direction)[1]->AsNumber(), (*Direction)[2]->AsNumber()));
        if (IsValid(RouteLight) && !ToSun.IsNearlyZero())
        {
            RouteLight->GetRootComponent()->SetMobility(EComponentMobility::Movable);
            // A directional light shines along its forward axis, away from the sun.
            RouteLight->SetActorRotation((-ToSun).Rotation());
            RouteLight->GetLightComponent()->SetLightColor(FLinearColor(FColor(
                static_cast<uint8>((*Color)[0]->AsNumber()),
                static_cast<uint8>((*Color)[1]->AsNumber()),
                static_cast<uint8>((*Color)[2]->AsNumber()))));
        }
    }

    const TArray<TSharedPtr<FJsonValue>>* AmbientColor = nullptr;
    if (Environment->TryGetArrayField(TEXT("ambientLightColor"), AmbientColor) &&
        AmbientColor->Num() == 3)
    {
        if (!IsValid(RouteAmbientLight))
        {
            // Reuse an existing level SkyLight before creating one, avoiding
            // an unnecessary second ambient-light actor.
            for (TActorIterator<ASkyLight> Existing(GetWorld()); Existing; ++Existing)
            {
                RouteAmbientLight = *Existing;
                break;
            }

            if (!IsValid(RouteAmbientLight))
            {
                RouteAmbientLight = GetWorld()->SpawnActor<ASkyLight>();
            }
        }

        if (IsValid(RouteAmbientLight))
        {
            USkyLightComponent* SkyLight = RouteAmbientLight->GetLightComponent();
            if (IsValid(SkyLight))
            {
                RouteAmbientLight->GetRootComponent()->SetMobility(EComponentMobility::Movable);
                SkyLight->SetMobility(EComponentMobility::Movable);
                SkyLight->SetLightColor(FLinearColor(FColor(
                    static_cast<uint8>((*AmbientColor)[0]->AsNumber()),
                    static_cast<uint8>((*AmbientColor)[1]->AsNumber()),
                    static_cast<uint8>((*AmbientColor)[2]->AsNumber()))));
                double AmbientIntensity = 100.0;
                Environment->TryGetNumberField(TEXT("ambientLightIntensity"), AmbientIntensity);
                UE_LOG(LogTemp, Display, TEXT("[OpenBVE Ambient] intensity=%.1f"), AmbientIntensity);
                // OpenBVE uses 100 for normal; a Sky Light uses 1.
                SkyLight->SetIntensity(static_cast<float>(AmbientIntensity / 100.0));
                SkyLight->RecaptureSky();
            }
        }
    }

    FString TextureId;
    double Width = 0.0;
    double Height = 0.0;
    double Repetition = 0.0;
    double Distance = 0.0;
    bool bKeepAspect = false;
    Environment->TryGetStringField(TEXT("backgroundTextureId"), TextureId);
    Environment->TryGetNumberField(TEXT("backgroundWidth"), Width);
    Environment->TryGetNumberField(TEXT("backgroundHeight"), Height);
    Environment->TryGetNumberField(TEXT("backgroundRepetition"), Repetition);
    Environment->TryGetNumberField(TEXT("backgroundDistance"), Distance);
    Environment->TryGetBoolField(TEXT("backgroundKeepAspect"), bKeepAspect);

    AppendBackgroundDiagnostic(FString::Printf(
        TEXT("Environment received: TextureId='%s', Width=%.3f, Height=%.3f, Repetition=%.3f, Distance=%.3f, KeepAspect=%d"),
        *TextureId, Width, Height, Repetition, Distance, bKeepAspect ? 1 : 0));

    if (TextureId.IsEmpty() || Width <= 0.0 || Height <= 0.0 || Repetition <= 0.0 || Distance <= 0.0)
    {
        AppendBackgroundDiagnostic(TEXT("Background hidden: one or more required environment values are invalid."));
        if (IsValid(BackgroundMesh))
        {
            BackgroundMesh->SetVisibility(false);
        }
        return;
    }
    if (!IsValid(UnlitMaterialTemplate))
    {
        AppendBackgroundDiagnostic(TEXT("ERROR: UnlitMaterialTemplate is not assigned; background cannot be displayed."));
        UE_LOG(LogTemp, Warning, TEXT("[OpenBVE Background] Assign UnlitMaterialTemplate to show the background."));
        return;
    }

    if (!IsValid(BackgroundMesh))
    {
        BackgroundMesh = NewObject<UProceduralMeshComponent>(this);
        BackgroundMesh->SetCollisionEnabled(ECollisionEnabled::NoCollision);
        BackgroundMesh->SetCastShadow(false);
        BackgroundMesh->bVisibleInRayTracing = false;
        BackgroundMesh->RegisterComponent();
        BackgroundKey.Reset();
    }
    BackgroundMesh->SetVisibility(true);

    const FString Key = FString::Printf(TEXT("%s|%f|%f|%d"), *TextureId, Repetition, Distance, bKeepAspect ? 1 : 0);
    if (Key == BackgroundKey)
    {
        // The Tick retry path handles missing background textures even when
        // no new environment snapshot is received.
        return;
    }
    BackgroundKey = Key;
    PendingBackgroundTextureId = TextureId;
    LastBackgroundTextureRetrySeconds = FPlatformTime::Seconds();
    AppendBackgroundDiagnostic(FString::Printf(
        TEXT("Building background mesh. Pending texture '%s'. ExistingTexture=%d"),
        *TextureId, CreatedTextures.Contains(TextureId) ? 1 : 0));

    // The same 32-sided cylinder as OpenBVE, scaled out to 5 km so that the
    // scenery stays in front of it. The angles seen by the camera are unchanged.
    const double Radius = 500000.0;
    double Bottom = -0.125;
    double Top = 0.375;
    if (bKeepAspect)
    {
        const double ImageHeight = PI * Height / (Width * Repetition);
        Bottom = -0.5 * ImageHeight;
        Top = 1.5 * ImageHeight;
    }

    constexpr int32 Sides = 32;
    TArray<FVector> Vertices;
    TArray<FVector2D> UVs;
    TArray<int32> Triangles;
    auto Point = [this, Radius](double Angle, double Up, double Out)
    {
        return ConvertOpenBVENormal(FVector(Out * FMath::Cos(Angle), Up, Out * FMath::Sin(Angle))).GetSafeNormal() *
            (Radius * FVector(Out, Up, 0.0).Size());
    };
    auto Add = [&Vertices, &UVs](const FVector& Position, double U, double V)
    {
        UVs.Add(FVector2D(U, V));
        return Vertices.Add(Position);
    };
    auto Face = [&Triangles](int32 A, int32 B, int32 C)
    {
        // Both windings, so it is visible from inside.
        Triangles.Append({ A, B, C, A, C, B });
    };

    const double Step = 2.0 * PI / Sides;
    const double UStep = -Repetition / Sides;
    double Angle = 2.61799387799149 - PI / Sides;
    double U = 0.5 * Repetition / Sides;
    for (int32 Side = 0; Side < Sides; ++Side, Angle += Step, U += UStep)
    {
        const int32 TopA = Add(Point(Angle, Top, 1.0), U, 0.005);
        const int32 BottomA = Add(Point(Angle, Bottom, 1.0), U, 0.995);
        const int32 BottomB = Add(Point(Angle + Step, Bottom, 1.0), U + UStep, 0.995);
        const int32 TopB = Add(Point(Angle + Step, Top, 1.0), U + UStep, 0.005);
        const int32 Zenith = Add(Point(0.0, Top, 0.0), U + 0.5 * UStep, 0.1);
        const int32 Nadir = Add(Point(0.0, Bottom, 0.0), U + 0.5 * UStep, 0.9);
        Face(TopA, BottomA, BottomB);
        Face(TopA, BottomB, TopB);
        Face(TopA, TopB, Zenith);
        Face(Nadir, BottomB, BottomA);
    }
    BackgroundMesh->CreateMeshSection(0, Vertices, Triangles, TArray<FVector>(), UVs,
        TArray<FColor>(), TArray<FProcMeshTangent>(), false);

    BackgroundMaterial = UMaterialInstanceDynamic::Create(UnlitMaterialTemplate, this);
    BackgroundMaterial->SetVectorParameterValue(TEXT("BaseColor"), FLinearColor::White);
    BackgroundMaterial->SetVectorParameterValue(TEXT("Color"), FLinearColor::White);
    BackgroundMaterial->SetScalarParameterValue(TEXT("Opacity"), 1.0f);
    BackgroundMesh->SetMaterial(0, BackgroundMaterial);

    TObjectPtr<UTexture2D>* Texture = CreatedTextures.Find(TextureId);
    if (Texture && IsValid(Texture->Get()))
    {
        BackgroundMaterial->SetTextureParameterValue(TextureParameterName, Texture->Get());
        AppendBackgroundDiagnostic(FString::Printf(
            TEXT("Background texture already available and bound: '%s' (%dx%d)."),
            *TextureId, Texture->Get()->GetSizeX(), Texture->Get()->GetSizeY()));
    }
    else
    {
        PendingTextureMaterials.FindOrAdd(TextureId).AddUnique(BackgroundMaterial);
        AppendBackgroundDiagnostic(FString::Printf(
            TEXT("Background texture not yet available; queued material binding and requesting '%s'."), *TextureId));
        RequestTextureWithRecovery(TextureId, false);
    }
}

FTransform AOpenBVEObjectImporter::OtherCarTransform(
    const TArray<TSharedPtr<FJsonValue>>& Data, int32 First) const
{
    auto Read = [&Data](int32 Index)
    {
        return FVector(Data[Index]->AsNumber(), Data[Index + 1]->AsNumber(), Data[Index + 2]->AsNumber());
    };
    return FTransform(
        MakeSafeOpenBVERotation(
            ConvertOpenBVENormal(Read(First + 4)), ConvertOpenBVENormal(Read(First + 7))),
        ConvertOpenBVEPosition(Read(First + 1)));
}

void AOpenBVEObjectImporter::UpdateOtherTrains(float DeltaTime)
{
    FString Response;
    while (IsValid(IpcActor) && IpcActor->DequeueOtherTrainStates(Response))
    {
        TSharedPtr<FJsonObject> Root;
        const TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(Response);
        const TArray<TSharedPtr<FJsonValue>>* Data = nullptr;
        double Time = 0.0;
        if (!FJsonSerializer::Deserialize(Reader, Root) || !Root.IsValid() ||
            !Root->TryGetNumberField(TEXT("sampleTime"), Time) ||
            !Root->TryGetArrayField(TEXT("carTransforms"), Data))
        {
            continue;
        }
        if (Time < OtherNewestTime - 1.0)
        {
            // OpenBVE restarted.
            OtherCarSamples.Reset();
        }
        else if (Time <= OtherNewestTime)
        {
            continue; // Same frame polled twice.
        }
        OtherNewestTime = Time;

        for (int32 First = 0; First + 9 < Data->Num(); First += 10)
        {
            TArray<FOtherCarSample>& Samples =
                OtherCarSamples.FindOrAdd(static_cast<int32>((*Data)[First]->AsNumber()));
            Samples.Add({ Time, OtherCarTransform(*Data, First) });
            if (Samples.Num() > 32)
            {
                Samples.RemoveAt(0);
            }
        }
    }

    // Play back at an even pace a little behind the newest sample.
    const double Target = OtherNewestTime - OtherTrainDelay;
    OtherPlayTime += DeltaTime;
    if (FMath::Abs(Target - OtherPlayTime) > 0.25)
    {
        OtherPlayTime = Target;
    }
    else
    {
        OtherPlayTime += (Target - OtherPlayTime) * FMath::Min(1.0, 2.0 * DeltaTime);
    }

    for (const auto& Pair : OtherCarAnchors)
    {
        const TArray<FOtherCarSample>* Samples = OtherCarSamples.Find(Pair.Key);
        if (!Samples || Samples->Num() == 0 || !IsValid(Pair.Value.Get()))
        {
            continue;
        }
        int32 Next = 0;
        while (Next < Samples->Num() && (*Samples)[Next].Time < OtherPlayTime)
        {
            ++Next;
        }

        FTransform Result;
        if (Next == 0)
        {
            Result = (*Samples)[0].Transform;
        }
        else if (Next == Samples->Num())
        {
            Result = Samples->Last().Transform;
        }
        else
        {
            const FOtherCarSample& A = (*Samples)[Next - 1];
            const FOtherCarSample& B = (*Samples)[Next];
            const double Alpha = (OtherPlayTime - A.Time) / (B.Time - A.Time);
            // Do not sweep across the map when a train is repositioned.
            if (FVector::DistSquared(A.Transform.GetLocation(), B.Transform.GetLocation()) > FMath::Square(5000.0))
            {
                Result = B.Transform;
            }
            else
            {
                Result.SetLocation(FMath::Lerp(A.Transform.GetLocation(), B.Transform.GetLocation(), Alpha));
                Result.SetRotation(FQuat::Slerp(A.Transform.GetRotation(), B.Transform.GetRotation(), Alpha));
            }
        }
        Pair.Value->SetWorldTransform(Result);
    }
}

void AOpenBVEObjectImporter::Tick(float DeltaTime)
{
    const double ImporterTickStartSeconds = FPlatformTime::Seconds();
    Super::Tick(DeltaTime);

    // Wait until the render thread has processed each UpdateResource command
    // before binding the texture or allowing snapshots to use it.
    for (auto FenceIt = TextureResourceFences.CreateIterator(); FenceIt; ++FenceIt)
    {
        const FString TextureId = FenceIt.Key();
        const TSharedPtr<FRenderCommandFence>& Fence = FenceIt.Value();
        if (!Fence.IsValid() || !Fence->IsFenceComplete())
        {
            continue;
        }

        TObjectPtr<UTexture2D>* Texture = CreatedTextures.Find(TextureId);
        if (Texture && IsValid(Texture->Get()))
        {
            UTexture2D* ReadyTexture = Texture->Get();
            ApplyTextureToPendingMaterials(TextureId, ReadyTexture);
            ApplyNightTextureToPendingMaterials(TextureId, ReadyTexture);

            if (PendingBackgroundTextureId == TextureId && IsValid(BackgroundMaterial))
            {
                BackgroundMaterial->SetTextureParameterValue(TextureParameterName, ReadyTexture);
                AppendBackgroundDiagnostic(FString::Printf(
                    TEXT("GPU resource ready and background texture bound: '%s' (%dx%d)."),
                    *TextureId, ReadyTexture->GetSizeX(), ReadyTexture->GetSizeY()));
                PendingBackgroundTextureId.Reset();
            }

            UE_LOG(LogTemp, Display,
                TEXT("[OpenBVE Texture Timeline] RESOURCE_READY ID=%s Size=%dx%d"),
                *TextureId, ReadyTexture->GetSizeX(), ReadyTexture->GetSizeY());
        }
        else
        {
            UE_LOG(LogTemp, Warning,
                TEXT("[OpenBVE Texture Timeline] RESOURCE_FENCE_COMPLETED_WITHOUT_TEXTURE ID=%s"),
                *TextureId);
        }
        FenceIt.RemoveCurrent();
    }

    UpdateOtherTrains(DeltaTime);

    // Retry the background texture independently of environment snapshot updates.
    if (!PendingBackgroundTextureId.IsEmpty() &&
        !CreatedTextures.Contains(PendingBackgroundTextureId))
    {
        const double NowSeconds = FPlatformTime::Seconds();
        if (NowSeconds - LastBackgroundTextureRetrySeconds >= 2.0)
        {
            LastBackgroundTextureRetrySeconds = NowSeconds;

            // A previous request may have exhausted the generic retry limit.
            // Reset only this background texture so it can keep retrying.
            if (!PendingTextureDecodeIds.Contains(PendingBackgroundTextureId))
            {
                AppendBackgroundDiagnostic(FString::Printf(
                    TEXT("Retrying background texture '%s'. Created=%d, Failed=%d, Attempts=%d, DecodePending=%d"),
                    *PendingBackgroundTextureId,
                    CreatedTextures.Contains(PendingBackgroundTextureId) ? 1 : 0,
                    FailedTextureIds.Contains(PendingBackgroundTextureId) ? 1 : 0,
                    TextureRequestAttempts.FindRef(PendingBackgroundTextureId),
                    PendingTextureDecodeIds.Contains(PendingBackgroundTextureId) ? 1 : 0));
                FailedTextureIds.Remove(PendingBackgroundTextureId);
                TextureRequestAttempts.Remove(PendingBackgroundTextureId);
                FallbackTextureRequestedIds.Remove(PendingBackgroundTextureId);
                RequestTextureWithRecovery(PendingBackgroundTextureId, true);
            }
        }
    }

    // .Brightness: fade the route sun and optional fill light using the
    // brightness value reported at the train's current track position.
    const float BrightnessScale =
        FMath::Lerp(MinimumRouteBrightness, 1.0f, RouteBrightness);

    if (IsValid(RouteLight))
    {
        ULightComponent* Light = RouteLight->GetLightComponent();
        if (IsValid(Light))
        {
            if (RouteLightFullIntensity < 0.0f)
            {
                RouteLightFullIntensity = Light->Intensity;
            }

            const float Wanted = RouteLightFullIntensity * BrightnessScale;
            const float Next = FMath::FInterpTo(
                Light->Intensity, Wanted, DeltaTime, 8.0f);

            if (!FMath::IsNearlyEqual(Next, Light->Intensity, 0.001f))
            {
                Light->SetIntensity(Next);
            }
        }
    }

    if (IsValid(RouteFillLight) &&
        RouteFillLight != RouteLight &&
        RouteLightFullIntensity >= 0.0f)
    {
        ULightComponent* FillLight = RouteFillLight->GetLightComponent();
        if (IsValid(FillLight))
        {
            // Keep the fill light at the configured fraction of the main
            // light at full route brightness, and fade it to zero at brightness 0.
            const float FillBrightnessScale =
                FMath::Clamp(RouteBrightness, 0.0f, 1.0f);
            const float Wanted = RouteLightFullIntensity *
                RouteFillLightIntensityRatio * FillBrightnessScale;

            const float Next = FMath::FInterpTo(
                FillLight->Intensity, Wanted, DeltaTime, 8.0f);

            if (!FMath::IsNearlyEqual(Next, FillLight->Intensity, 0.001f))
            {
                FillLight->SetIntensity(Next);
            }
        }
    }

    // The sky/background uses an unlit material, so dim its texture explicitly
    // with route .Brightness rather than relying on the Directional Lights.
    if (IsValid(BackgroundMaterial))
    {
        const float BrightnessInput = FMath::Clamp(RouteBrightness, 0.0f, 1.0f);

        const float CurvedBrightness = FMath::Pow(
            BrightnessInput,
            BackgroundBrightnessExponent);

        const float Wanted = FMath::Lerp(
            MinimumRouteBackgroundBrightness,
            FMath::Max(1.0f, BackgroundBrightnessMultiplier),
            CurvedBrightness);

        if (CurrentRouteBackgroundBrightness < 0.0f)
        {
            CurrentRouteBackgroundBrightness = Wanted;
        }
        else
        {
            CurrentRouteBackgroundBrightness = FMath::FInterpTo(
                CurrentRouteBackgroundBrightness, Wanted, DeltaTime, 8.0f);
        }

        const float BackgroundScale = FMath::Clamp(
            CurrentRouteBackgroundBrightness,
            0.0f,
            FMath::Max(1.0f, BackgroundBrightnessMultiplier));

        BackgroundMaterial->SetVectorParameterValue(
            TEXT("BaseColor"),
            FLinearColor(BackgroundScale, BackgroundScale, BackgroundScale, 1.0f));
    }

    // The background surrounds the viewer and never gets closer.
    if (IsValid(BackgroundMesh))
    {
        UWorld* World = GetWorld();
        if (World != nullptr)
        {
            APlayerController* Player = World->GetFirstPlayerController();
            if (Player != nullptr && Player->PlayerCameraManager != nullptr)
            {
                const FVector CameraLocation =
                    Player->PlayerCameraManager->GetCameraLocation();

                BackgroundMesh->SetWorldLocation(CameraLocation);
            }
        }
    }

    // Move each car's anchor to the latest state. Ticking after the IPC actor
    // keeps the cars in the same frame as the camera.
    if (IsValid(IpcActor))
    {
        AddTickPrerequisiteActor(IpcActor);

        const TArray<FOpenBVECarState>& Cars = IpcActor->Cars;

        for (const FOpenBVECarState& Car : Cars)
        {
            TObjectPtr<USceneComponent>* Anchor = CarAnchors.Find(Car.Index);

            const FVector Forward = ConvertOpenBVENormal(
                FVector(Car.DirectionX, Car.DirectionY, Car.DirectionZ));

            const FVector Up = ConvertOpenBVENormal(
                FVector(Car.UpX, Car.UpY, Car.UpZ));

            if (Anchor && IsValid(Anchor->Get()) &&
                !Forward.IsNearlyZero() && !Up.IsNearlyZero())
            {
                const FTransform CarTransform(
                    MakeSafeOpenBVERotation(Forward, Up),
                    ConvertOpenBVEPosition(
                        FVector(Car.WorldX, Car.WorldY, Car.WorldZ)));

                (*Anchor)->SetWorldTransform(CarTransform);
            }
        }
    }

    // Resolve the train actor that consumes this IPC stream. Interior geometry
    // is parented to its root so it inherits train translation and rotation.
    if (!IsValid(TrainActor) && GetWorld() && IsValid(IpcActor))
    {
        for (TActorIterator<AOpenBVETrainActor> It(GetWorld()); It; ++It)
        {
            if (It->IpcActor == IpcActor)
            {
                TrainActor = *It;
                UE_LOG(LogTemp, Display,
                    TEXT("[OpenBVE Interior] Bound cab geometry to train actor %s."),
                    *GetNameSafe(TrainActor));
                break;
            }
        }
    }

    // Resolve the active camera from the player's view target. Retry until the
    // camera actor has activated itself as the view target.
    if (!IsValid(InteriorCameraActor))
    {
        if (UWorld* World = GetWorld())
        {
            if (APlayerController* PlayerController = World->GetFirstPlayerController())
            {
                InteriorCameraActor =
                    Cast<AOpenBVECameraActor>(PlayerController->GetViewTarget());
            }
        }
    }

    // Low-frequency heartbeat to distinguish an inactive importer from a
    // snapshot-dispatch problem and to expose every condition of the interior
    // camera-state gate. Keep this outside all import/IPC gates.
    static double LastImporterHeartbeatSeconds = 0.0;
    const double ImporterNowSeconds = FPlatformTime::Seconds();
    if (ImporterNowSeconds - LastImporterHeartbeatSeconds >= 5.0)
    {
        const bool bIpcValid = IsValid(IpcActor);
        const bool bCameraStateValid =
            bIpcValid && IpcActor->CameraStateValid;
        const bool bInteriorModeValid =
            bIpcValid && IpcActor->CameraState.bInteriorModeValid;
        const bool bCameraIsInterior =
            bIpcValid && IpcActor->CameraState.bIsInterior;
        const bool bInteriorGateOpen =
            bIpcValid && bCameraStateValid && bInteriorModeValid;

        const TCHAR* InteriorGateReason =
            !bIpcValid ? TEXT("IPC_INVALID") :
            !bCameraStateValid ? TEXT("CAMERA_STATE_INVALID") :
            !bInteriorModeValid ? TEXT("INTERIOR_MODE_INVALID") :
            TEXT("OPEN");

        UE_LOG(
            LogTemp,
            Warning,
            TEXT("[OpenBVE Importer Heartbeat] Tick active | AutoImport=%s | IPCValid=%s | StaticReceived=%s | StaticRevision=%d | TrainReceived=%s | TrainRevision=%d | SnapshotActive=%s | ActiveIsTrain=%s | CameraStateValid=%s | InteriorModeValid=%s | IsInterior=%s | InteriorGate=%s | GateReason=%s"),
            bImportAutomatically ? TEXT("true") : TEXT("false"),
            bIpcValid ? TEXT("true") : TEXT("false"),
            bIpcValid && IpcActor->StaticObjectSnapshotReceived ? TEXT("true") : TEXT("false"),
            bIpcValid ? IpcActor->StaticObjectSnapshotRevision : INDEX_NONE,
            bIpcValid && IpcActor->TrainObjectSnapshotReceived ? TEXT("true") : TEXT("false"),
            bIpcValid ? IpcActor->TrainObjectSnapshotRevision : INDEX_NONE,
            bSnapshotProcessingActive ? TEXT("true") : TEXT("false"),
            bActiveSnapshotIsTrain ? TEXT("true") : TEXT("false"),
            bCameraStateValid ? TEXT("true") : TEXT("false"),
            bInteriorModeValid ? TEXT("true") : TEXT("false"),
            bCameraIsInterior ? TEXT("true") : TEXT("false"),
            bInteriorGateOpen ? TEXT("OPEN") : TEXT("CLOSED"),
            InteriorGateReason);
        if (bIpcValid && bCameraStateValid)
        {
            const FVector CameraOpenBVE(
                IpcActor->CameraState.X,
                IpcActor->CameraState.Y,
                IpcActor->CameraState.Z);
            const FVector TrainOpenBVE(
                IpcActor->WorldX,
                IpcActor->WorldY,
                IpcActor->WorldZ);
            const FVector CameraMinusTrain = CameraOpenBVE - TrainOpenBVE;

            UE_LOG(
                LogTemp,
                Warning,
                TEXT("[OpenBVE Interior Origin Debug] Camera=(%.3f, %.3f, %.3f) | Train=(%.3f, %.3f, %.3f) | CameraMinusTrain=(%.3f, %.3f, %.3f) | CameraInterior=%s"),
                CameraOpenBVE.X, CameraOpenBVE.Y, CameraOpenBVE.Z,
                TrainOpenBVE.X, TrainOpenBVE.Y, TrainOpenBVE.Z,
                CameraMinusTrain.X, CameraMinusTrain.Y, CameraMinusTrain.Z,
                bCameraIsInterior ? TEXT("true") : TEXT("false"));
        }

        LastImporterHeartbeatSeconds = ImporterNowSeconds;
    }

    // Keep cab components in world space. Camera mode controls visibility only;
    // it must not attach or move cab geometry with the camera.
    if (IsValid(IpcActor) &&
        IpcActor->CameraStateValid &&
        IpcActor->CameraState.bInteriorModeValid)
    {
        const bool bIsInteriorCamera = IpcActor->CameraState.bIsInterior;
        for (UProceduralMeshComponent* Component : ImportedTrainComponents)
        {
            if (!IsValid(Component))
            {
                continue;
            }

            const bool bIsInteriorComponent =
                ImportedTrainInteriorComponents.Contains(Component);

            const bool bShouldBeVisible =
                bIsInteriorCamera ? bIsInteriorComponent : !bIsInteriorComponent;

            // Avoid redundant visibility changes, which can enqueue render-state work.
            if (Component->IsVisible() != bShouldBeVisible)
            {
                UE_LOG(
                    LogTemp,
                    Warning,
                    TEXT("[OpenBVE Component Lifecycle] Visibility change | %s | %s -> %s | CameraInterior=%s"),
                    *Component->GetName(),
                    Component->IsVisible() ? TEXT("visible") : TEXT("hidden"),
                    bShouldBeVisible ? TEXT("visible") : TEXT("hidden"),
                    bIsInteriorCamera ? TEXT("true") : TEXT("false"));
                Component->SetVisibility(bShouldBeVisible, true);
            }
        }

        // Emit a compact diagnostic periodically so we can distinguish a
        // visibility problem from an incorrect camera-relative transform.
        static double LastInteriorDiagnosticSeconds = 0.0;
        const double InteriorDiagnosticNow = FPlatformTime::Seconds();
        if (InteriorDiagnosticNow - LastInteriorDiagnosticSeconds >= 5.0)
        {
            int32 VisibleInteriorCount = 0;
            UProceduralMeshComponent* SampleInteriorComponent = nullptr;
            for (UProceduralMeshComponent* Component : ImportedTrainInteriorComponents)
            {
                if (!IsValid(Component))
                {
                    continue;
                }
                if (Component->IsVisible())
                {
                    ++VisibleInteriorCount;
                }
                if (!SampleInteriorComponent)
                {
                    SampleInteriorComponent = Component;
                }
            }

            const USceneComponent* CameraRootComponent =
                IsValid(InteriorCameraActor) ? InteriorCameraActor->GetRootComponent() : nullptr;
            const FTransform CameraTransform =
                IsValid(CameraRootComponent)
                    ? CameraRootComponent->GetComponentTransform()
                    : FTransform::Identity;
            UE_LOG(
                LogTemp,
                Warning,
                TEXT("[OpenBVE Interior State] CameraInterior=%s | ModeValid=%s | Visible=%d/%d | Camera=%s"),
                bIsInteriorCamera ? TEXT("true") : TEXT("false"),
                IpcActor->CameraState.bInteriorModeValid ? TEXT("true") : TEXT("false"),
                VisibleInteriorCount,
                ImportedTrainInteriorComponents.Num(),
                *CameraTransform.ToHumanReadableString());

            // Log every cab component independently. Component transforms describe
            // placement in the scene; local bounds and section vertices describe
            // the geometry before the component transform is applied.
            for (UProceduralMeshComponent* InteriorComponent : ImportedTrainInteriorComponents)
            {
                if (!IsValid(InteriorComponent))
                {
                    continue;
                }

                const FBoxSphereBounds LocalBounds =
                    InteriorComponent->GetLocalBounds();
                const FVector LocalBoundsMin =
                    LocalBounds.Origin - LocalBounds.BoxExtent;
                const FVector LocalBoundsMax =
                    LocalBounds.Origin + LocalBounds.BoxExtent;

                UE_LOG(
                    LogTemp,
                    Verbose,
                    TEXT("[OpenBVE Interior Geometry] Component=%s | Parent=%s | Relative=%s | World=%s | LocalMin=%s | LocalMax=%s | Sections=%d"),
                    *InteriorComponent->GetName(),
                    *GetNameSafe(InteriorComponent->GetAttachParent()),
                    *InteriorComponent->GetRelativeTransform().ToHumanReadableString(),
                    *InteriorComponent->GetComponentTransform().ToHumanReadableString(),
                    *LocalBoundsMin.ToString(),
                    *LocalBoundsMax.ToString(),
                    InteriorComponent->GetNumSections());

                if (FProcMeshSection* Section = InteriorComponent->GetProcMeshSection(0))
                {
                    const int32 VertexCountToLog =
                        FMath::Min(4, Section->ProcVertexBuffer.Num());
                    for (int32 VertexIndex = 0; VertexIndex < VertexCountToLog; ++VertexIndex)
                    {
                        UE_LOG(
                            LogTemp,
                            Verbose,
                            TEXT("[OpenBVE Interior Vertex] Component=%s | Section=0 | Vertex=%d | LocalPosition=%s"),
                            *InteriorComponent->GetName(),
                            VertexIndex,
                            *Section->ProcVertexBuffer[VertexIndex].Position.ToString());
                    }
                }
            }
            LastInteriorDiagnosticSeconds = InteriorDiagnosticNow;
        }
    }
    // Process texture responses received by the IPC worker.
// This runs on the Unreal game thread.

    int32 TextureResponsesProcessed = 0;
    const double TextureProcessingStartSeconds = FPlatformTime::Seconds();

    if (IsValid(IpcActor) && ActiveTextureDecodeJobs == 0)
    {
        FString TextureResponse;

        // Decode only one texture at a time. Do not drain the IPC response queue
        // while a decode is active: each response may contain a large Base64
        // payload, and retaining several of them can exhaust virtual memory.
        constexpr int32 MaxTextureResponsesReceivedPerFrame = 1;
        int32 TextureResponsesReceivedThisFrame = 0;
        while (TextureResponsesReceivedThisFrame < MaxTextureResponsesReceivedPerFrame &&
            IpcActor->DequeueTextureResponse(TextureResponse))
        {
            PendingTextureResponseQueue.Enqueue(MoveTemp(TextureResponse));
            ++TextureResponsesReceivedThisFrame;
        }

        constexpr int32 MaxConcurrentTextureDecodeJobs = 1;
        while (ActiveTextureDecodeJobs < MaxConcurrentTextureDecodeJobs &&
            PendingTextureResponseQueue.Dequeue(TextureResponse))
        {
            const double SingleTextureStartSeconds = FPlatformTime::Seconds();
            const bool bTextureProcessed = ParseTextureResponse(TextureResponse);
            const double SingleTextureMs =
                (FPlatformTime::Seconds() - SingleTextureStartSeconds) * 1000.0;
            ++TextureResponsesProcessed;

            if (SingleTextureMs >= 2.0)
            {
                UE_LOG(
                    LogTemp,
                    Display,
                    TEXT("[OpenBVE PERF] TEXTURE | Response: %.1f ms | Characters: %d | Parsed: %d"),
                    SingleTextureMs,
                    TextureResponse.Len(),
                    bTextureProcessed ? 1 : 0);
            }
        }
    }

    // Consume completed CPU decode jobs on the game thread. Limit texture creation
    // to one per frame for now; a configurable time/byte upload budget follows later.
    int32 TextureUploadsProcessed = 0;
    constexpr int32 MaxTextureUploadsPerFrame = 1;

    if (CompletedTextureDecodeQueue.IsValid())
    {
        TSharedPtr<FOpenBVETextureDecodeResult, ESPMode::ThreadSafe> Completed;
        while (TextureUploadsProcessed < MaxTextureUploadsPerFrame &&
            CompletedTextureDecodeQueue->Dequeue(Completed))
        {
            if (!Completed.IsValid())
            {
                continue;
            }

            --ActiveTextureDecodeJobs;
            if (CompletedTextureResultsPending.IsValid())
            {
                CompletedTextureResultsPending->Decrement();
            }
            const FString& TextureId = Completed->Key;
            FOpenBVETexturePixels& Prepared = Completed->Value;
            PendingTextureDecodeIds.Remove(TextureId);

            ++TextureDecodeCompletionsTotal;
            ++TextureDecodeCompletionsSinceTelemetry;
            TextureDecodeMsSinceTelemetry += Prepared.DecodeMs;
            TextureDecodeMsMax = FMath::Max(TextureDecodeMsMax, Prepared.DecodeMs);

            if (Prepared.bNeedsFallback)
            {
                if (!FallbackTextureRequestedIds.Contains(TextureId))
                {
                    FallbackTextureRequestedIds.Add(TextureId);
                    RequestTextureWithRecovery(TextureId, true);
                    UE_LOG(
                        LogTemp,
                        Warning,
                        TEXT("[OpenBVE Textures] Direct loading failed; requested Base64 fallback: %s"),
                        *TextureId);
                }
                continue;
            }

            if (Prepared.bDecodeFailed)
            {
                UE_LOG(
                    LogTemp,
                    Error,
                    TEXT("[OpenBVE Textures] Image decode failed; snapshot may retry the request: %s"),
                    *TextureId);
                continue;
            }

            UE_LOG(
                LogTemp,
                Display,
                TEXT("[OpenBVE Texture Alpha] %s | Opaque: %d | Transparent: %d | Semi-transparent: %d"),
                *TextureId,
                Prepared.OpaquePixelCount,
                Prepared.TransparentPixelCount,
                Prepared.SemiTransparentPixelCount);

            DecodedTextures.Add(TextureId, MoveTemp(Prepared));
            if (const FOpenBVETexturePixels* StoredPixels = DecodedTextures.Find(TextureId))
            {
                const bool bTextureAlreadyCreated = CreatedTextures.Contains(TextureId);
                const double TextureCreateStartSeconds = FPlatformTime::Seconds();
                UTexture2D* CreatedTexture =
                    CreateTextureFromPixels(TextureId, *StoredPixels);
                const double TextureCreateMs =
                    (FPlatformTime::Seconds() - TextureCreateStartSeconds) * 1000.0;

                if (IsValid(CreatedTexture) && !bTextureAlreadyCreated)
                {
                    ++TexturesCreatedTotal;
                    ++TexturesCreatedSinceTelemetry;
                    const int64 TextureBytes = StoredPixels->RGBA.Num();
                    TextureBytesCreatedSinceTelemetry += TextureBytes;
                    TextureCreateMsSinceTelemetry += TextureCreateMs;
                    TextureCreateMsMax = FMath::Max(TextureCreateMsMax, TextureCreateMs);
                }
            }

            ++TextureUploadsProcessed;
        }
    }

    // A successful CPU decode is not sufficient for snapshot readiness. If
    // transient UTexture2D creation failed, retry from retained RGBA data
    // without requesting and decoding the same texture from OpenBVE again.
    // Retry at most one texture per frame, with a two-second per-ID interval.
    {
        const double RetryNowSeconds = FPlatformTime::Seconds();
        for (const TPair<FString, FOpenBVETexturePixels>& DecodedPair : DecodedTextures)
        {
            const FString& TextureId = DecodedPair.Key;
            TObjectPtr<UTexture2D>* ExistingTexture = CreatedTextures.Find(TextureId);
            if (ExistingTexture && IsValid(ExistingTexture->Get()) && IsTextureResourceReady(TextureId))
            {
                TextureCreateRetryLastAttemptSeconds.Remove(TextureId);
                continue;
            }

            double* LastAttemptSeconds =
                TextureCreateRetryLastAttemptSeconds.Find(TextureId);
            if (LastAttemptSeconds &&
                RetryNowSeconds - *LastAttemptSeconds < 2.0)
            {
                continue;
            }

            TextureCreateRetryLastAttemptSeconds.Add(TextureId, RetryNowSeconds);
            UTexture2D* RetriedTexture =
                CreateTextureFromPixels(TextureId, DecodedPair.Value);
            if (IsValid(RetriedTexture))
            {
                UE_LOG(
                    LogTemp,
                    Warning,
                    TEXT("[OpenBVE Textures] Recovered Unreal texture creation from cached pixels: %s"),
                    *TextureId);
                TextureCreateRetryLastAttemptSeconds.Remove(TextureId);
            }
            else
            {
                UE_LOG(
                    LogTemp,
                    Warning,
                    TEXT("[OpenBVE Textures] Unreal texture creation still pending; will retry from cached pixels: %s"),
                    *TextureId);
            }
            break;
        }
    }

    const double TextureProcessingMs =
        (FPlatformTime::Seconds() - TextureProcessingStartSeconds) * 1000.0;

    // Report pipeline throughput and distinguish CPU decode backlog from
   // decoded textures that have not yet become Unreal UTexture2D resources.
    const double TextureTelemetryNow = FPlatformTime::Seconds();
    if (LastTexturePipelineTelemetryTime <= 0.0)
    {
        LastTexturePipelineTelemetryTime = TextureTelemetryNow;
    }
    else if (TextureTelemetryNow - LastTexturePipelineTelemetryTime >= 2.0)
    {
        const double IntervalSeconds =
            TextureTelemetryNow - LastTexturePipelineTelemetryTime;
        int32 SnapshotTexturesMissingDecode = 0;
        int32 SnapshotTexturesAwaitingCreate = 0;

        if (bPreparedTextureWaitCacheValid)
        {
            for (const FString& RequiredTextureId : PreparedRequiredTextureIds)
            {
                const TObjectPtr<UTexture2D>* CreatedTexture =
                    CreatedTextures.Find(RequiredTextureId);
                const bool bTextureCreated =
                    CreatedTexture && IsValid(CreatedTexture->Get()) &&
                    IsTextureResourceReady(RequiredTextureId);

                if (!DecodedTextures.Contains(RequiredTextureId))
                {
                    ++SnapshotTexturesMissingDecode;
                }
                if (!bTextureCreated)
                {
                    ++SnapshotTexturesAwaitingCreate;
                }
            }
        }

        const double DecodeAverageMs =
            TextureDecodeCompletionsSinceTelemetry > 0
            ? TextureDecodeMsSinceTelemetry / TextureDecodeCompletionsSinceTelemetry
            : 0.0;
        const double CreateAverageMs =
            TexturesCreatedSinceTelemetry > 0
            ? TextureCreateMsSinceTelemetry / TexturesCreatedSinceTelemetry
            : 0.0;
        const double CreatedPerSecond =
            TexturesCreatedSinceTelemetry / IntervalSeconds;
        const double MiBPerSecond =
            (static_cast<double>(TextureBytesCreatedSinceTelemetry) /
                (1024.0 * 1024.0)) / IntervalSeconds;

        UE_LOG(
            LogTemp,
            Display,
            TEXT("[OpenBVE PERF] TEXTURE PIPELINE | Decode active: %d | Decoded results waiting: %d | Pending decode IDs: %d | Decode completed total: %lld (+%d) | Decode avg/max: %.2f/%.2f ms | Unreal textures created: %lld (+%d, %.1f/s) | Upload data: %.2f MiB/s | Create avg/max: %.2f/%.2f ms | Snapshot missing decode: %d | Snapshot decoded awaiting create: %d"),
            ActiveTextureDecodeJobs,
            CompletedTextureResultsPending.IsValid()
            ? CompletedTextureResultsPending->GetValue()
            : 0,
            PendingTextureDecodeIds.Num(),
            TextureDecodeCompletionsTotal,
            TextureDecodeCompletionsSinceTelemetry,
            DecodeAverageMs,
            TextureDecodeMsMax,
            TexturesCreatedTotal,
            TexturesCreatedSinceTelemetry,
            CreatedPerSecond,
            MiBPerSecond,
            CreateAverageMs,
            TextureCreateMsMax,
            SnapshotTexturesMissingDecode,
            SnapshotTexturesAwaitingCreate);

        LastTexturePipelineTelemetryTime = TextureTelemetryNow;
        TextureDecodeCompletionsSinceTelemetry = 0;
        TexturesCreatedSinceTelemetry = 0;
        TextureBytesCreatedSinceTelemetry = 0;
        TextureDecodeMsSinceTelemetry = 0.0;
        TextureCreateMsSinceTelemetry = 0.0;
    }

    if (TextureResponsesProcessed > 0 && TextureProcessingMs >= 1.0)
    {
        UE_LOG(
            LogTemp,
            Display,
            TEXT("[OpenBVE PERF] TEXTURES | Responses: %d | Total: %.1f ms"),
            TextureResponsesProcessed,
            TextureProcessingMs);
    }

    if (bImportAutomatically && IsValid(IpcActor))
    {
        // Two passes, so a waiting cab snapshot cannot hold moving scenery and
        // other trains back to a later frame.
        for (int32 Pass = 0; Pass < 2; ++Pass)
        {
        // Start a new snapshot only when no other snapshot is being processed.
        if (!bSnapshotProcessingActive)
        {
            const double SnapshotActivationStartSeconds = FPlatformTime::Seconds();
            // Give scenery snapshots priority.
            if (IpcActor->StaticObjectSnapshotReceived &&
                IpcActor->StaticObjectSnapshotRevision != LastProcessedSnapshotRevision &&
                IpcActor->StaticObjectSnapshotJson.IsValid() && !IpcActor->StaticObjectSnapshotJson->IsEmpty())
            {
                bSnapshotProcessingActive = true;
                bActiveSnapshotIsTrain = false;
                ActiveSnapshotRevision = IpcActor->StaticObjectSnapshotRevision;
                ActiveSnapshotJson = MoveTemp(IpcActor->StaticObjectSnapshotJson);

                UE_LOG(
                    LogTemp,
                    Display,
                    TEXT("[OpenBVE Objects] Started scenery snapshot revision %d."),
                    ActiveSnapshotRevision);
            }
            if (bSnapshotProcessingActive)
            {
                UE_LOG(
                    LogTemp,
                    Display,
                    TEXT("[OpenBVE PERF] SNAPSHOT ACTIVATE | %s | Revision: %d | JSON: %d characters | Move: %.3f ms"),
                    bActiveSnapshotIsCab ? TEXT("CAB") : (bActiveSnapshotIsTrain ? TEXT("TRAIN") : TEXT("SCENERY")),
                    ActiveSnapshotRevision,
                    (ActiveSnapshotJson.IsValid() ? ActiveSnapshotJson->Len() : 0), 
                    (FPlatformTime::Seconds() - SnapshotActivationStartSeconds) * 1000.0);
            }
            // After the initial train import, prioritize the higher-rate animated cab channel.
            else if (bInitialTrainSnapshotImported && IpcActor->CabObjectSnapshotReceived && IpcActor->CabObjectSnapshotRevision != LastProcessedCabSnapshotRevision &&
                IpcActor->CabObjectSnapshotJson.IsValid() && !IpcActor->CabObjectSnapshotJson->IsEmpty())
            {
                bSnapshotProcessingActive = true;
                bActiveSnapshotIsTrain = true;
                bActiveSnapshotIsCab = true;
                ActiveSnapshotRevision = IpcActor->CabObjectSnapshotRevision;
                ActiveSnapshotJson = MoveTemp(IpcActor->CabObjectSnapshotJson);
                UE_LOG(LogTemp, Display, TEXT("[OpenBVE Cab Objects] Started snapshot revision %d | JSON=%d characters."), ActiveSnapshotRevision, ActiveSnapshotJson.IsValid() ? ActiveSnapshotJson->Len() : 0);
            }
            else if (IpcActor->DynamicObjectSnapshotReceived &&
                IpcActor->DynamicObjectSnapshotRevision != LastProcessedDynamicSnapshotRevision &&
                IpcActor->DynamicObjectSnapshotJson.IsValid() &&
                !IpcActor->DynamicObjectSnapshotJson->IsEmpty())
            {
                bSnapshotProcessingActive = true;
                bActiveSnapshotIsTrain = false;
                bActiveSnapshotIsDynamic = true;
                ActiveSnapshotRevision = IpcActor->DynamicObjectSnapshotRevision;
                ActiveSnapshotJson = MoveTemp(IpcActor->DynamicObjectSnapshotJson);

                UE_LOG(LogTemp, Display,
                    TEXT("[OpenBVE Dynamic Objects] Started snapshot revision %d | JSON=%d characters."),
                    ActiveSnapshotRevision,
                    ActiveSnapshotJson.IsValid() ? ActiveSnapshotJson->Len() : 0);
            }
            else if (IpcActor->TrainObjectSnapshotReceived &&
                IpcActor->TrainObjectSnapshotRevision != LastProcessedTrainSnapshotRevision &&
                IpcActor->TrainObjectSnapshotJson.IsValid() && !IpcActor->TrainObjectSnapshotJson->IsEmpty())
            {
                bSnapshotProcessingActive = true;
                bActiveSnapshotIsTrain = true;
                ActiveSnapshotRevision = IpcActor->TrainObjectSnapshotRevision;
                ActiveSnapshotJson = MoveTemp(IpcActor->TrainObjectSnapshotJson);

                UE_LOG(
                    LogTemp,
                    Warning,
                    TEXT("[OpenBVE Train Snapshot Activated] Revision=%d | JSONValid=%s | JSONLength=%d"),
                    ActiveSnapshotRevision,
                    ActiveSnapshotJson.IsValid() ? TEXT("true") : TEXT("false"),
                    ActiveSnapshotJson.IsValid() ? ActiveSnapshotJson->Len() : 0);
            }
        }

        // Continue processing the active snapshot.
        if (bSnapshotProcessingActive)
        {
            ImportSnapshotFromJson(
                ActiveSnapshotJson,
                bActiveSnapshotIsTrain,
                ActiveSnapshotRevision,
                bActiveSnapshotIsDynamic,
                bActiveSnapshotIsCab);

            // Check whether this exact snapshot revision has finished importing.
            const int32 LastProcessedRevision = bActiveSnapshotIsCab
                ? LastProcessedCabSnapshotRevision
                : (bActiveSnapshotIsTrain
                ? LastProcessedTrainSnapshotRevision
                : (bActiveSnapshotIsDynamic
                    ? LastProcessedDynamicSnapshotRevision
                    : LastProcessedSnapshotRevision));

            if (LastProcessedRevision == ActiveSnapshotRevision)
            {
                // Release the IPC worker's request gate only after the importer
                // has consumed this exact snapshot revision.
                if (IsValid(IpcActor))
                {
                    IpcActor->NotifySnapshotImportComplete(
                        bActiveSnapshotIsTrain,
                        bActiveSnapshotIsDynamic,
                        bActiveSnapshotIsCab);
                }

                UE_LOG(
                    LogTemp,
                    Display,
                    TEXT("[OpenBVE Objects] Finished %s snapshot revision %d."),
                    bActiveSnapshotIsCab ? TEXT("cab") : (bActiveSnapshotIsTrain ? TEXT("train") : TEXT("scenery")),
                    ActiveSnapshotRevision);

                // The train snapshot is selected only after any earlier scenery
                // snapshot has completed. Resume car-state updates only after
                // this first full train import has also finished.
                if (bActiveSnapshotIsTrain)
                {
                    bInitialTrainSnapshotImported = true;
                    UE_LOG(LogTemp, Display,
                        TEXT("[OpenBVE Train Textures] Geometry import complete; waiting for %d required Unreal textures."),
                        InitialTrainRequiredTextureIds.Num());
                }

                bSnapshotProcessingActive = false;
                bActiveSnapshotIsTrain = false;
                bActiveSnapshotIsDynamic = false;
                bActiveSnapshotIsCab = false;
                ActiveSnapshotRevision = INDEX_NONE;
                ActiveSnapshotJson.Reset();
            }
        }

        // Still waiting (e.g. for textures): try again next frame.
        if (bSnapshotProcessingActive)
        {
            break;
        }
        }
    }

    // Do not resume car-state polling merely because train geometry was built.
    // Wait until every texture referenced by the initial train snapshot has
    // been created as a valid Unreal texture. CreateTextureFromPixels also
    // applies queued daytime/nighttime material bindings before returning.
    if (bInitialTrainSnapshotImported && IsValid(IpcActor))
    {
        int32 MissingUnrealTextures = 0;
        int32 FailedTextures = 0;
        for (const FString& TextureId : InitialTrainRequiredTextureIds)
        {
            const TObjectPtr<UTexture2D>* Texture = CreatedTextures.Find(TextureId);
            if (!Texture || !IsValid(Texture->Get()) ||
                !IsTextureResourceReady(TextureId))
            {
                ++MissingUnrealTextures;
                if (FailedTextureIds.Contains(TextureId))
                {
                    ++FailedTextures;
                }
            }
        }

        // Textures that have permanently failed must not pause the train forever.
        if (MissingUnrealTextures == FailedTextures)
        {
            UE_LOG(LogTemp, Display,
                TEXT("[OpenBVE Train Textures] Initial train textures fully created and bound (%d textures). Enabling car-state polling."),
                InitialTrainRequiredTextureIds.Num());
            IpcActor->SetInitialSnapshotLoadingComplete(true);
            bInitialTrainSnapshotImported = false;
            InitialTrainRequiredTextureIds.Reset();
        }
        else
        {
            static double LastInitialTrainTextureWaitLogSeconds = 0.0;
            const double Now = FPlatformTime::Seconds();
            if (Now - LastInitialTrainTextureWaitLogSeconds >= 5.0)
            {
                UE_LOG(LogTemp, Warning,
                    TEXT("[OpenBVE Train Textures] Still waiting for %d Unreal textures (%d permanently failed); car-state polling remains paused."),
                    MissingUnrealTextures, FailedTextures);
                LastInitialTrainTextureWaitLogSeconds = Now;
            }
        }
    }

    const double ImporterTickMs =
        (FPlatformTime::Seconds() - ImporterTickStartSeconds) * 1000.0;
    if (ImporterTickMs >= 10.0)
    {
        UE_LOG(
            LogTemp,
            Display,
            TEXT("[OpenBVE PERF] IMPORTER TICK | Total: %.1f ms | Texture responses: %d | DeltaTime: %.1f ms"),
            ImporterTickMs,
            TextureResponsesProcessed,
            DeltaTime * 1000.0);
    }
}

FVector AOpenBVEObjectImporter::ConvertOpenBVEPosition(const FVector& Value) const
{
    const double UnrealY = bInvertOpenBVEHorizontalAxis ? -Value.X : Value.X;
    return FVector(Value.Z, UnrealY, Value.Y) * OpenBVEUnitsToCentimeters;
}

FVector AOpenBVEObjectImporter::ConvertOpenBVENormal(const FVector& Value) const
{
    const double UnrealY = bInvertOpenBVEHorizontalAxis ? -Value.X : Value.X;
    FVector Result(Value.Z, UnrealY, Value.Y);
    Result.Normalize();
    return Result;
}

void AOpenBVEObjectImporter::ClearImportedObjects()
{
    // Gather components from both owning arrays and instance maps before
    // clearing any container. This also catches components that were registered
    // in a map but not retained in the corresponding array.
    TSet<UProceduralMeshComponent*> ComponentsToDestroy;

    for (const TPair<FDynamicInstanceGroupKey, TObjectPtr<UInstancedStaticMeshComponent>>& Pair : DynamicInstanceGroups)
    {
        if (IsValid(Pair.Value.Get()))
        {
            Pair.Value->DestroyComponent();
        }
    }
    DynamicInstanceGroups.Reset();
    DynamicInstanceLocations.Reset();
    DynamicStaticMeshesById.Reset();
    FailedDynamicStaticMeshIds.Reset();

    for (const TObjectPtr<UProceduralMeshComponent>& Component : ImportedComponents)
    {
        if (IsValid(Component.Get()))
        {
            ComponentsToDestroy.Add(Component.Get());
        }
    }

    for (const TObjectPtr<UProceduralMeshComponent>& Component : ImportedDynamicComponents)
    {
        if (IsValid(Component.Get()))
        {
            ComponentsToDestroy.Add(Component.Get());
        }
    }

    for (const TObjectPtr<UProceduralMeshComponent>& Component : ImportedTrainComponents)
    {
        if (IsValid(Component.Get()))
        {
            ComponentsToDestroy.Add(Component.Get());
        }
    }

    for (const TObjectPtr<UProceduralMeshComponent>& Component : ImportedTrainInteriorComponents)
    {
        if (IsValid(Component.Get()))
        {
            ComponentsToDestroy.Add(Component.Get());
        }
    }

    for (const TPair<int32, TObjectPtr<UProceduralMeshComponent>>& Pair : ImportedComponentsByInstanceId)
    {
        if (IsValid(Pair.Value.Get()))
        {
            ComponentsToDestroy.Add(Pair.Value.Get());
        }
    }

    for (const TPair<int32, TObjectPtr<UProceduralMeshComponent>>& Pair : ImportedDynamicComponentsByInstanceId)
    {
        if (IsValid(Pair.Value.Get()))
        {
            ComponentsToDestroy.Add(Pair.Value.Get());
        }
    }

    for (const TPair<int32, TObjectPtr<UProceduralMeshComponent>>& Pair : ImportedTrainComponentsByInstanceId)
    {
        if (IsValid(Pair.Value.Get()))
        {
            ComponentsToDestroy.Add(Pair.Value.Get());
        }
    }

    for (UProceduralMeshComponent* Component : ComponentsToDestroy)
    {
        if (IsValid(Component))
        {
            UE_LOG(LogTemp, Warning,
                TEXT("[OpenBVE Component Lifecycle] Destroying imported component | Name=%s | Registered=%d | Owner=%s"),
                *Component->GetName(),
                Component->IsRegistered() ? 1 : 0,
                IsValid(Component->GetOwner()) ? *Component->GetOwner()->GetName() : TEXT("none"));
            Component->DestroyComponent();
        }
    }

    ImportedComponents.Reset();
    ImportedComponentsByInstanceId.Reset();
    ImportedTrainComponents.Reset();
    ImportedDynamicComponents.Reset();
    ImportedDynamicComponentsByInstanceId.Reset();
    DynamicInstanceLocations.Reset();
    DynamicInstanceGroups.Reset();
    DynamicStaticMeshesById.Reset();
    DynamicInstanceMeshIds.Reset();
    TrainInstanceMeshIds.Reset();
    ImportedTrainInteriorComponents.Reset();
    ImportedTrainComponentsByInstanceId.Reset();

    ImportedInstanceCount = 0;
    ImportedMeshCount = 0;
    bHasImportedSnapshot = false;
    bPreparedTextureWaitCacheValid = false;
    PreparedRequiredTextureIds.Reset();
    PreparedTextureWaitRevision = INDEX_NONE;
    CachedSnapshotJsonLength = 0;

    LastProcessedSnapshotRevision = INDEX_NONE;
    LastProcessedTrainSnapshotRevision = INDEX_NONE;
    LastProcessedDynamicSnapshotRevision = INDEX_NONE;
    LastProcessedCabSnapshotRevision = INDEX_NONE;
    bActiveSnapshotIsCab = false;
    bPendingJsonParseIsCab = false;
    bPreparedTextureWaitIsCab = false;
    bInitialTrainSnapshotImported = false;
    InitialTrainRequiredTextureIds.Reset();
}

void AOpenBVEObjectImporter::ResetImportedSession(const FString& NewSessionId)
{
    if (NewSessionId.IsEmpty() || NewSessionId == CachedSessionId)
    {
        return;
    }

    UE_LOG(
        LogTemp,
        Warning,
        TEXT("[OpenBVE IPC SESSION] New exporter generation %s (previous %s). Clearing imported geometry and mesh definitions."),
        *NewSessionId,
        *CachedSessionId);

    ClearImportedObjects();

    CachedSceneryRoot.Reset();
    CachedTrainRoot.Reset();
    CachedDynamicRoot.Reset();
    CachedCabRoot.Reset();
    CachedMeshDefinitions.Reset();
    LoggedMissingMeshIds.Reset();
    CachedSceneryRevision = INDEX_NONE;
    CachedTrainRevision = INDEX_NONE;
    CachedDynamicRevision = INDEX_NONE;
    CachedCabRevision = INDEX_NONE;
    LastProcessedCabSnapshotRevision = INDEX_NONE;
    LastEnvironmentAppliedSceneryRevision = INDEX_NONE;
    LastRouteBrightnessAppliedTrainRevision = INDEX_NONE;
    LastSnapshotWaitDiagnosticSeconds = 0.0;

    bPreparedTextureWaitCacheValid = false;
    PreparedRequiredTextureIds.Reset();
    bInitialTrainSnapshotImported = false;
    InitialTrainRequiredTextureIds.Reset();

    CachedSessionId = NewSessionId;

    if (IsValid(IpcActor))
    {
        IpcActor->SetInitialSnapshotLoadingComplete(false);
    }
}

void AOpenBVEObjectImporter::ImportSnapshot()
{
    if (!IsValid(IpcActor))
    {
        UE_LOG(LogTemp, Warning, TEXT("[OpenBVE Objects] IPC actor is unavailable."));
        return;
    }

    ImportSnapshotFromJson(
        IpcActor->StaticObjectSnapshotJson,
        false,
        IpcActor->StaticObjectSnapshotRevision);
}

void AOpenBVEObjectImporter::ImportTrainSnapshot()
{
    UE_LOG(
        LogTemp,
        Warning,
        TEXT("[OpenBVE Train Snapshot Import] Called | IPCValid=%s | JSONValid=%s | JSONLength=%d | Revision=%d"),
        IsValid(IpcActor) ? TEXT("true") : TEXT("false"),
        (IsValid(IpcActor) && IpcActor->TrainObjectSnapshotJson.IsValid()) ? TEXT("true") : TEXT("false"),
        (IsValid(IpcActor) && IpcActor->TrainObjectSnapshotJson.IsValid()) ? IpcActor->TrainObjectSnapshotJson->Len() : 0,
        IsValid(IpcActor) ? IpcActor->TrainObjectSnapshotRevision : INDEX_NONE);

    if (!IsValid(IpcActor) || !IpcActor->TrainObjectSnapshotJson.IsValid() || IpcActor->TrainObjectSnapshotJson->IsEmpty())
    {
        UE_LOG(LogTemp, Warning,
            TEXT("[OpenBVE Train Objects] No train snapshot JSON is available."));
        return;
    }

    ImportSnapshotFromJson(
        IpcActor->TrainObjectSnapshotJson,
        true,
        IpcActor->TrainObjectSnapshotRevision);
}


void AOpenBVEObjectImporter::ImportSnapshotFromJson(
    TSharedPtr<FString, ESPMode::ThreadSafe>& SnapshotJson,
    bool bTrainSnapshot,
    int32 SnapshotRevision,
    bool bDynamicSnapshot,
    bool bCabSnapshot)
{
    if (bTrainSnapshot)
    {
        UE_LOG(
            LogTemp,
            Warning,
            TEXT("[OpenBVE Train Snapshot Import] Entered | JSONValid=%s | JSONLength=%d | Revision=%d"),
            SnapshotJson.IsValid() ? TEXT("true") : TEXT("false"),
            SnapshotJson.IsValid() ? SnapshotJson->Len() : 0,
            SnapshotRevision);
    }

    auto& TargetComponents = bTrainSnapshot
        ? ImportedTrainComponents
        : (bDynamicSnapshot ? ImportedDynamicComponents : ImportedComponents);

    auto& TargetComponentsByInstanceId = bTrainSnapshot
        ? ImportedTrainComponentsByInstanceId
        : (bDynamicSnapshot ? ImportedDynamicComponentsByInstanceId : ImportedComponentsByInstanceId);
    

    // Select the cache belonging to this snapshot type.
    TSharedPtr<FJsonObject>& CachedRoot = bCabSnapshot
        ? CachedCabRoot
        : (bTrainSnapshot ? CachedTrainRoot
            : (bDynamicSnapshot ? CachedDynamicRoot : CachedSceneryRoot));

    int32& CachedRevision = bCabSnapshot
        ? CachedCabRevision
        : (bTrainSnapshot ? CachedTrainRevision
            : (bDynamicSnapshot ? CachedDynamicRevision : CachedSceneryRevision));

    const int32 CurrentRevision = SnapshotRevision;
    if (bTrainSnapshot && SnapshotJson.IsValid())
    {
        UE_LOG(LogTemp, Warning,
            TEXT("[OBUE CACHE CHECK] JSON length=%d | Current revision=%d | Cached revision=%d | Cache valid=%d"),
            SnapshotJson->Len(),
            SnapshotRevision,
            CachedRevision,
            CachedRoot.IsValid() ? 1 : 0);
    }
    // Parse each new snapshot revision off the game thread. The JSON tree is
    // handed back to the game thread before any importer state or UObjects are touched.
    if (!CachedRoot.IsValid() || CachedRevision != CurrentRevision)
    {
        if (bSnapshotJsonParseInProgress)
        {
            // The importer processes one active snapshot at a time. Avoid launching
            // duplicate work while this revision is being deserialized.
            return;
        }

        if (!SnapshotJson.IsValid() || SnapshotJson->IsEmpty())
        {
            UE_LOG(LogTemp, Warning,
                TEXT("[OpenBVE Objects] Snapshot JSON buffer is unavailable for revision %d."),
                CurrentRevision);
            return;
        }

        bSnapshotJsonParseInProgress = true;
        bPendingJsonParseIsTrain = bTrainSnapshot;
        bPendingJsonParseIsDynamic = bDynamicSnapshot;
        bPendingJsonParseIsCab = bCabSnapshot;
        PendingJsonParseRevision = CurrentRevision;

        const TWeakObjectPtr<AOpenBVEObjectImporter> WeakThis(this);
        const int32 JsonLength = SnapshotJson->Len();
        CachedSnapshotJsonLength = JsonLength;

        // Transfer shared ownership of the large JSON buffer into the worker task.
        TSharedPtr<FString, ESPMode::ThreadSafe> JsonToParse = MoveTemp(SnapshotJson);

        Async(EAsyncExecution::ThreadPool,
            [WeakThis,
            JsonToParse = MoveTemp(JsonToParse),
            bTrainSnapshot,
            bDynamicSnapshot,
            bCabSnapshot,
            CurrentRevision,
            JsonLength]()
            {
                const double JsonParseStartSeconds = FPlatformTime::Seconds();
                TSharedPtr<FJsonObject> ParsedRoot;

                const TSharedRef<TJsonReader<>> Reader =
                    TJsonReaderFactory<>::Create(*JsonToParse);

                const bool bParseSucceeded =
                    FJsonSerializer::Deserialize(Reader, ParsedRoot) &&
                    ParsedRoot.IsValid();

                const double JsonParseMs =
                    (FPlatformTime::Seconds() - JsonParseStartSeconds) * 1000.0;

                AsyncTask(ENamedThreads::GameThread,
                    [WeakThis,
                     ParsedRoot = MoveTemp(ParsedRoot),
                     bParseSucceeded,
                     bTrainSnapshot,
                     bDynamicSnapshot,
                     bCabSnapshot,
                     CurrentRevision,
                     JsonParseMs,
                    JsonLength]() mutable
                    {
                        if (!WeakThis.IsValid())
                        {
                            return;
                        }

                        AOpenBVEObjectImporter* Importer = WeakThis.Get();

                        // Ignore a completion that no longer matches the active parse.
                        if (!Importer->bSnapshotJsonParseInProgress ||
                            Importer->bPendingJsonParseIsTrain != bTrainSnapshot ||
                            Importer->bPendingJsonParseIsDynamic != bDynamicSnapshot ||
                            Importer->bPendingJsonParseIsCab != bCabSnapshot ||
                            Importer->PendingJsonParseRevision != CurrentRevision)
                        {
                            return;
                        }

                        Importer->bSnapshotJsonParseInProgress = false;
                        Importer->bPendingJsonParseIsTrain = false;
                        Importer->bPendingJsonParseIsDynamic = false;
                        Importer->bPendingJsonParseIsCab = false;
                        Importer->PendingJsonParseRevision = INDEX_NONE;

                        if (!bParseSucceeded || !ParsedRoot.IsValid())
                        {
                            UE_LOG(
                                LogTemp,
                                Error,
                                TEXT("[OpenBVE Objects] %s snapshot JSON could not be parsed (revision %d)."),
                                bTrainSnapshot ? TEXT("TRAIN") : TEXT("SCENERY"),
                                CurrentRevision);

                            // Mark the bad revision as consumed so it is not retried every frame.
                            if (bCabSnapshot)
                            {
                                Importer->LastProcessedCabSnapshotRevision = CurrentRevision;
                            }
                            else if (bTrainSnapshot)
                            {
                                Importer->LastProcessedTrainSnapshotRevision = CurrentRevision;
                            }
                            else if (bDynamicSnapshot)
                            {
                                Importer->LastProcessedDynamicSnapshotRevision = CurrentRevision;
                            }
                            else
                            {
                                Importer->LastProcessedSnapshotRevision = CurrentRevision;
                            }
                            return;
                        }

                        FString IncomingSessionId;
                        if (ParsedRoot->TryGetStringField(
                            TEXT("sessionId"),
                            IncomingSessionId) &&
                            !IncomingSessionId.IsEmpty())
                        {
                            Importer->ResetImportedSession(IncomingSessionId);
                        }

                        if (bCabSnapshot)
                        {
                            Importer->CachedCabRoot = MoveTemp(ParsedRoot);
                            Importer->CachedCabRevision = CurrentRevision;
                        }
                        else if (bTrainSnapshot)
                        {
                            Importer->CachedTrainRoot = MoveTemp(ParsedRoot);
                            Importer->CachedTrainRevision = CurrentRevision;
                        }
                        else if (bDynamicSnapshot)
                        {
                            Importer->CachedDynamicRoot = MoveTemp(ParsedRoot);
                            Importer->CachedDynamicRevision = CurrentRevision;
                        }
                        else
                        {
                            Importer->CachedSceneryRoot = MoveTemp(ParsedRoot);
                            Importer->CachedSceneryRevision = CurrentRevision;
                        }

                        UE_LOG(
                            LogTemp,
                            Display,
                            TEXT("[OpenBVE PERF] %s | Background JSON parse: %.1f ms | JSON: %d characters"),
                            bTrainSnapshot ? TEXT("TRAIN") : TEXT("SCENERY"),
                            JsonParseMs,
                            JsonLength);
                    });
            });

        return;
    }

    // Reuse the cached parsed JSON after its background parse has completed.
    TSharedPtr<FJsonObject> Root = CachedRoot;
    const double SnapshotPreparationStartSeconds = FPlatformTime::Seconds();

    UE_LOG(
        LogTemp,
        Warning,
        TEXT("[OpenBVE Objects] Preparing %s snapshot revision %d. Original JSON length: %d"),
        bTrainSnapshot ? TEXT("TRAIN") : (bDynamicSnapshot ? TEXT("DYNAMIC") : TEXT("SCENERY")),
        CurrentRevision,
        CachedSnapshotJsonLength);
        
        

   

    const TCHAR* SnapshotField = bTrainSnapshot
        ? TEXT("trainObjects")
        : (bDynamicSnapshot ? TEXT("dynamicObjects") : TEXT("staticObjects"));

    TSharedPtr<FJsonObject> Snapshot =
        GetObjectField(Root, SnapshotField);

    if (!Snapshot.IsValid())
    {
        Snapshot = Root;
    }

    // Apply time-sensitive environment state immediately after JSON parsing,
    // before geometry or texture readiness can hold this snapshot for many frames.
    if (!bTrainSnapshot && !bDynamicSnapshot &&
        LastEnvironmentAppliedSceneryRevision != CurrentRevision)
    {
        TSharedPtr<FJsonObject> Environment = GetObjectField(Root, TEXT("environment"));
        if (!Environment.IsValid())
        {
            Environment = GetObjectField(Snapshot, TEXT("environment"));
        }
        if (Environment.IsValid())
        {
            ApplyEnvironment(Environment);
            LastEnvironmentAppliedSceneryRevision = CurrentRevision;
        }
    }

    if (bTrainSnapshot &&
        LastRouteBrightnessAppliedTrainRevision != CurrentRevision)
    {
        double EarlyBrightness = 1.0;
        const bool bHasBrightness =
            Snapshot->TryGetNumberField(TEXT("routeBrightness"), EarlyBrightness) ||
            Root->TryGetNumberField(TEXT("routeBrightness"), EarlyBrightness);
        if (bHasBrightness)
        {
            RouteBrightness = FMath::Clamp(
                static_cast<float>(EarlyBrightness), 0.0f, 1.0f);
            LastRouteBrightnessAppliedTrainRevision = CurrentRevision;
        }
    }

    // Track.AmbientLight at the camera, refreshed with every train snapshot.
    const TArray<TSharedPtr<FJsonValue>>* CameraAmbient = nullptr;
    if (bTrainSnapshot && IsValid(RouteAmbientLight) &&
        Snapshot->TryGetArrayField(TEXT("cameraAmbient"), CameraAmbient) && CameraAmbient->Num() == 4)
    {
        if (USkyLightComponent* SkyLight = RouteAmbientLight->GetLightComponent())
        {
            SkyLight->SetLightColor(FLinearColor(FColor(
                static_cast<uint8>((*CameraAmbient)[0]->AsNumber()),
                static_cast<uint8>((*CameraAmbient)[1]->AsNumber()),
                static_cast<uint8>((*CameraAmbient)[2]->AsNumber()))));
            SkyLight->SetIntensity(static_cast<float>((*CameraAmbient)[3]->AsNumber() / 100.0));
        }
    }

    const TArray<TSharedPtr<FJsonValue>>* MeshArray =
        GetArrayField(Snapshot, TEXT("meshDefinitions"));
    if (!MeshArray)
    {
        MeshArray = GetArrayField(Snapshot, TEXT("meshes"));
    }

    const TArray<TSharedPtr<FJsonValue>>* InstanceArray =
        GetArrayField(Snapshot, TEXT("instances"));

    if (!MeshArray || !InstanceArray)
    {
        FString RootFields;
        if (Root.IsValid())
        {
            for (const TPair<FString, TSharedPtr<FJsonValue>>& Pair : Root->Values)
            {
                if (!RootFields.IsEmpty())
                {
                    RootFields += TEXT(", ");
                }
                RootFields += Pair.Key;
            }
        }

        FString SnapshotFields;
        if (Snapshot.IsValid() && Snapshot != Root)
        {
            for (const TPair<FString, TSharedPtr<FJsonValue>>& Pair : Snapshot->Values)
            {
                if (!SnapshotFields.IsEmpty())
                {
                    SnapshotFields += TEXT(", ");
                }
                SnapshotFields += Pair.Key;
            }
        }

        const FString JsonPreview = SnapshotJson.IsValid()
            ? SnapshotJson->Left(600)
            : TEXT("<no snapshot JSON>");

        UE_LOG(LogTemp, Error,
            TEXT("[OpenBVE Objects] Invalid %s snapshot revision %d: MeshArray=%d InstanceArray=%d | RootFields=[%s] | NestedFields=[%s] | JSON=%s"),
            bTrainSnapshot ? TEXT("TRAIN") : (bDynamicSnapshot ? TEXT("DYNAMIC") : TEXT("SCENERY")),
            SnapshotRevision,
            MeshArray ? 1 : 0,
            InstanceArray ? 1 : 0,
            *RootFields,
            *SnapshotFields,
            *JsonPreview);

        // Consume malformed revisions rather than retrying the same response
        // on every frame. A later poll supplies a new revision.
        if (bTrainSnapshot)
        {
            LastProcessedTrainSnapshotRevision = SnapshotRevision;
        }
        else if (bDynamicSnapshot)
        {
            LastProcessedDynamicSnapshotRevision = SnapshotRevision;
        }
        else
        {
            LastProcessedSnapshotRevision = SnapshotRevision;
        }
        return;
    }

    // Check the cached required-texture set before scanning instances or
    // rebuilding mesh maps. This snapshot revision has already been prepared,
    // so while its textures are pending we only need to poll their readiness.
    if (bPreparedTextureWaitCacheValid &&
        bPreparedTextureWaitIsTrain == bTrainSnapshot &&
        bPreparedTextureWaitIsDynamic == bDynamicSnapshot &&
        bPreparedTextureWaitIsCab == bCabSnapshot &&
        PreparedTextureWaitRevision == CurrentRevision)
    {
        int32 MissingCachedTextureCount = 0;
        int32 CachedTexturesAwaitingDecode = 0;
        int32 CachedTexturesAwaitingUnrealCreate = 0;

        for (const FString& TextureId : PreparedRequiredTextureIds)
        {
            if (FailedTextureIds.Contains(TextureId))
            {
                continue;
            }

            const TObjectPtr<UTexture2D>* CreatedTexture =
                CreatedTextures.Find(TextureId);
            const bool bTextureCreated =
                CreatedTexture && IsValid(CreatedTexture->Get()) &&
                IsTextureResourceReady(TextureId);

            if (bTextureCreated)
            {
                continue;
            }

            ++MissingCachedTextureCount;

            if (DecodedTextures.Contains(TextureId))
            {
                // Decoded pixels are not sufficient for snapshot import:
                // materials need a valid Unreal texture object. The texture
                // creation retry loop in Tick will retry this cached pixel data.
                ++CachedTexturesAwaitingUnrealCreate;
            }
            else
            {
                ++CachedTexturesAwaitingDecode;
                RequestTextureWithRecovery(TextureId);
            }
        }

        if (MissingCachedTextureCount > 0)
        {
            const double WaitNow = FPlatformTime::Seconds();
            if (WaitNow - LastSnapshotWaitDiagnosticSeconds >= 5.0)
            {
                UE_LOG(
                    LogTemp,
                    Warning,
                    TEXT("[OpenBVE Snapshot Wait] Type=%s | Revision=%d | Instances=%d | RequiredTextures=%d | MissingTextures=%d | AwaitingDecode=%d | AwaitingUnrealCreate=%d | CachedMeshes=%d | JSONChars=%d"),
                    bTrainSnapshot ? TEXT("TRAIN") : (bDynamicSnapshot ? TEXT("DYNAMIC") : TEXT("SCENERY")),
                    CurrentRevision,
                    InstanceArray->Num(),
                    PreparedRequiredTextureIds.Num(),
                    MissingCachedTextureCount,
                    CachedTexturesAwaitingDecode,
                    CachedTexturesAwaitingUnrealCreate,
                    CachedMeshDefinitions.Num(),
                    CachedSnapshotJsonLength);
                LastSnapshotWaitDiagnosticSeconds = WaitNow;
            }
            return;
        }

        // All required textures are ready. Rebuild the local preparation data
        // once, then continue through the normal import path.
        bPreparedTextureWaitCacheValid = false;
        PreparedRequiredTextureIds.Reset();
    }
    else if (bPreparedTextureWaitCacheValid)
    {
        // A different snapshot revision became active before the previous
        // wait completed. Discard the old revision's required-texture set.
        bPreparedTextureWaitCacheValid = false;
        PreparedRequiredTextureIds.Reset();
    }

    UE_LOG(
        LogTemp,
        Verbose,
        TEXT("[OpenBVE Interior Trace] TrainSnapshot=%d | Root trainObjects=%d | Snapshot instances=%d | Instance count=%d"),
        bTrainSnapshot ? 1 : 0,
        Root.IsValid() && Root->HasField(TEXT("trainObjects")) ? 1 : 0,
        Snapshot.IsValid() && Snapshot->HasField(TEXT("instances")) ? 1 : 0,
        InstanceArray ? InstanceArray->Num() : -1
    );

    // Use the persistent mesh-definition cache directly. Copying the
    // complete map for every snapshot adds avoidable game-thread work.
    TMap<int32, TSharedPtr<FJsonObject>>& MeshesById = CachedMeshDefinitions;

    const double MeshCacheUpdateStartSeconds = FPlatformTime::Seconds();
    const int32 MeshCacheSizeBefore = MeshesById.Num();
    int32 ValidMeshObjectCount = 0;
    int32 InvalidMeshObjectCount = 0;
    int32 MissingMeshIdCount = 0;
    int32 NewMeshDefinitionCount = 0;
    int32 ExistingMeshDefinitionCount = 0;
    uint64 MeshValidationCycles = 0;
    uint64 MeshObjectExtractionCycles = 0;
    uint64 MeshIdLookupCycles = 0;
    uint64 MeshCacheFindCycles = 0;
    uint64 MeshCacheAddCycles = 0;

    for (const TSharedPtr<FJsonValue>& MeshValue : *MeshArray)
    {
        uint64 OperationStartCycles = FPlatformTime::Cycles64();
        const bool bValidMeshValue =
            MeshValue.IsValid() && MeshValue->Type == EJson::Object;
        MeshValidationCycles += FPlatformTime::Cycles64() - OperationStartCycles;

        if (!bValidMeshValue)
        {
            ++InvalidMeshObjectCount;
            continue;
        }

        OperationStartCycles = FPlatformTime::Cycles64();
        TSharedPtr<FJsonObject> Mesh = MeshValue->AsObject();
        MeshObjectExtractionCycles += FPlatformTime::Cycles64() - OperationStartCycles;

        if (!Mesh.IsValid())
        {
            ++InvalidMeshObjectCount;
            continue;
        }

        ++ValidMeshObjectCount;
        double MeshIdNumber = INDEX_NONE;

        OperationStartCycles = FPlatformTime::Cycles64();
        const bool bHasMeshId =
            Mesh->TryGetNumberField(TEXT("meshId"), MeshIdNumber);
        MeshIdLookupCycles += FPlatformTime::Cycles64() - OperationStartCycles;

        if (!bHasMeshId)
        {
            ++MissingMeshIdCount;
            continue;
        }

        const int32 MeshId = static_cast<int32>(MeshIdNumber);

        OperationStartCycles = FPlatformTime::Cycles64();
        const bool bMeshAlreadyCached = MeshesById.Find(MeshId) != nullptr;
        MeshCacheFindCycles += FPlatformTime::Cycles64() - OperationStartCycles;

        if (bMeshAlreadyCached)
        {
            ++ExistingMeshDefinitionCount;
        }
        else
        {
            ++NewMeshDefinitionCount;
        }

         // Mesh definitions are stable within an exporter session. Keep the
        // first definition and avoid replacing an existing shared JSON object,
        // which can recursively destroy the previous object and its nested data.
        if (!bMeshAlreadyCached)
        {
            OperationStartCycles = FPlatformTime::Cycles64();
            MeshesById.Add(MeshId, Mesh);
            MeshCacheAddCycles += FPlatformTime::Cycles64() - OperationStartCycles;
        }
    }

    const double MeshCacheUpdateMs =
        (FPlatformTime::Seconds() - MeshCacheUpdateStartSeconds) * 1000.0;
    const double MeshValidationMs =
        FPlatformTime::ToMilliseconds64(MeshValidationCycles);
    const double MeshObjectExtractionMs =
        FPlatformTime::ToMilliseconds64(MeshObjectExtractionCycles);
    const double MeshIdLookupMs =
        FPlatformTime::ToMilliseconds64(MeshIdLookupCycles);
    const double MeshCacheFindMs =
        FPlatformTime::ToMilliseconds64(MeshCacheFindCycles);
    const double MeshCacheAddMs =
        FPlatformTime::ToMilliseconds64(MeshCacheAddCycles);
    const int32 MeshCacheSizeAfter = MeshesById.Num();

    // Identify the meshes referenced by this snapshot. Their textures are
    // required for correct material selection (especially texture alpha).
    // Other mesh textures are still requested in advance, but must not hold
    // up importing the current snapshot.
    TSet<int32> SnapshotMeshIds;

    const double InstanceMeshScanStartSeconds = FPlatformTime::Seconds();

    for (const TSharedPtr<FJsonValue>& InstanceValue : *InstanceArray)
    {
        if (!InstanceValue.IsValid() || InstanceValue->Type != EJson::Object)
        {
            continue;
        }

        const TSharedPtr<FJsonObject> Instance = InstanceValue->AsObject();
        double MeshIdNumber = INDEX_NONE;

        if (Instance.IsValid() &&
            Instance->TryGetNumberField(TEXT("meshId"), MeshIdNumber))
        {
            SnapshotMeshIds.Add(static_cast<int32>(MeshIdNumber));
        }
    }

    const double InstanceMeshScanMs =
        (FPlatformTime::Seconds() - InstanceMeshScanStartSeconds) * 1000.0;

    const double TextureDiscoveryStartSeconds = FPlatformTime::Seconds();

    TSet<FString> RequiredTextureIds;

    auto CollectMeshTextureIds =
        [](const TSharedPtr<FJsonObject>& Mesh, TSet<FString>& OutTextureIds)
    {
        if (!Mesh.IsValid())
        {
            return;
        }

        const TArray<TSharedPtr<FJsonValue>>* Materials =
            GetArrayField(Mesh, TEXT("materials"));

        if (!Materials)
        {
            return;
        }

        const TCHAR* TextureFields[] =
        {
            TEXT("daytimeTextureId"),
            TEXT("nighttimeTextureId"),
            TEXT("lightMapTextureId")
        };

        for (const TSharedPtr<FJsonValue>& MaterialValue : *Materials)
        {
            if (!MaterialValue.IsValid() ||
                MaterialValue->Type != EJson::Object)
            {
                continue;
            }

            const TSharedPtr<FJsonObject> Material = MaterialValue->AsObject();

            for (const TCHAR* Field : TextureFields)
            {
                FString TextureId;

                if (Material->TryGetStringField(Field, TextureId) &&
                    !TextureId.IsEmpty())
                {
                    OutTextureIds.Add(TextureId);
                }
            }
        }
    };

    // Collect textures for the meshes actually referenced by this snapshot.
    for (int32 MeshId : SnapshotMeshIds)
    {
        if (const TSharedPtr<FJsonObject>* Mesh = MeshesById.Find(MeshId))
        {
            CollectMeshTextureIds(*Mesh, RequiredTextureIds);
        }
    }

    const double TextureDiscoveryMs =
        (FPlatformTime::Seconds() - TextureDiscoveryStartSeconds) * 1000.0;

    UE_LOG(
        LogTemp,
        Display,
        TEXT("[OpenBVE Texture Timeline] SNAPSHOT UTC=%.6f Kind=%s Revision=%d Meshes=%d RequiredTextures=%d DiscoveryMs=%.3f"),
        FPlatformTime::Seconds(),
        bDynamicSnapshot ? TEXT("DYNAMIC") : (bTrainSnapshot ? TEXT("TRAIN") : (bCabSnapshot ? TEXT("CAB") : TEXT("STATIC"))),
        CurrentRevision,
        SnapshotMeshIds.Num(),
        RequiredTextureIds.Num(),
        TextureDiscoveryMs);

    int32 TextureTimelineLogged = 0;
    for (const FString& TextureId : RequiredTextureIds)
    {
        if (TextureTimelineLogged++ >= 24) break;
        const TObjectPtr<UTexture2D>* Existing = CreatedTextures.Find(TextureId);
        UE_LOG(LogTemp, Display, TEXT("[OpenBVE Texture Timeline] SNAPSHOT_TEXTURE Kind=%s Revision=%d ID=%s Created=%d ResourceReady=%d Decoded=%d PendingDecode=%d Failed=%d"), bDynamicSnapshot ? TEXT("DYNAMIC") : (bTrainSnapshot ? TEXT("TRAIN") : (bCabSnapshot ? TEXT("CAB") : TEXT("STATIC"))), CurrentRevision, *TextureId, Existing && IsValid(Existing->Get()) ? 1 : 0, IsTextureResourceReady(TextureId) ? 1 : 0, DecodedTextures.Contains(TextureId) ? 1 : 0, PendingTextureDecodeIds.Contains(TextureId) ? 1 : 0, FailedTextureIds.Contains(TextureId) ? 1 : 0);
    }

    if (IsValid(IpcActor))
    {
        // Request current-snapshot textures first so their materials can be
        // selected and the visible geometry can be imported promptly.
        for (const FString& TextureId : RequiredTextureIds)
        {
            const TObjectPtr<UTexture2D>* CreatedTexture =
                CreatedTextures.Find(TextureId);
            const bool bTextureCreated =
                CreatedTexture && IsValid(CreatedTexture->Get());

            if (!bTextureCreated &&
                !DecodedTextures.Contains(TextureId) &&
                !FailedTextureIds.Contains(TextureId))
            {
                RequestTextureWithRecovery(TextureId);
            }
        }

        // Do not preload textures from unrelated cached mesh definitions.
        // The importer waits for every texture referenced by this snapshot before
        // marking it complete, so the next snapshot cannot begin while this
        // snapshot's texture imports are still in flight.
    }

    // Wait only for textures referenced by this snapshot. Textures belonging
    // to distant/future objects continue loading in the background.
    int32 MissingRequiredTextureCount = 0;

    for (const FString& TextureId : RequiredTextureIds)
    {
        const TObjectPtr<UTexture2D>* CreatedTexture =
            CreatedTextures.Find(TextureId);
        const bool bTextureCreated =
            CreatedTexture && IsValid(CreatedTexture->Get());

        if (!bTextureCreated && !FailedTextureIds.Contains(TextureId))
        {
            if (MissingRequiredTextureCount < 10)
            {
                UE_LOG(
                    LogTemp,
                    Warning,
                    TEXT("[OpenBVE Textures] Waiting for Unreal texture creation: %s | Decoded=%d"),
                    *TextureId,
                    DecodedTextures.Contains(TextureId) ? 1 : 0);
            }

            ++MissingRequiredTextureCount;
        }
    }

    const double SnapshotPreparationMs =
        (FPlatformTime::Seconds() - SnapshotPreparationStartSeconds) * 1000.0;

    if (SnapshotPreparationMs >= 1.0)
    {
        UE_LOG(
            LogTemp,
            Display,
            TEXT("[OpenBVE PERF] %s | Snapshot preparation: %.1f ms | Mesh cache: %.2f ms | Validate: %.3f ms | AsObject: %.3f ms | Read meshId: %.3f ms | Find: %.3f ms | Add: %.3f ms | Mesh objects valid/invalid: %d/%d | IDs missing: %d | IDs new/existing: %d/%d | Cache size: %d->%d | Instance scan: %.2f ms | Texture discovery: %.2f ms | Instances: %d | Mesh definitions: %d | Required textures: %d | Missing textures: %d"),
            bTrainSnapshot ? TEXT("TRAIN") : TEXT("SCENERY"),
            SnapshotPreparationMs,
            MeshCacheUpdateMs,
            MeshValidationMs,
            MeshObjectExtractionMs,
            MeshIdLookupMs,
            MeshCacheFindMs,
            MeshCacheAddMs,
            ValidMeshObjectCount,
            InvalidMeshObjectCount,
            MissingMeshIdCount,
            NewMeshDefinitionCount,
            ExistingMeshDefinitionCount,
            MeshCacheSizeBefore,
            MeshCacheSizeAfter,
            InstanceMeshScanMs,
            TextureDiscoveryMs,
            InstanceArray ? InstanceArray->Num() : 0,
            MeshArray ? MeshArray->Num() : 0,
            RequiredTextureIds.Num(),
            MissingRequiredTextureCount);
    }

    if (MissingRequiredTextureCount > 0)
    {
        // Cache the required set for this exact snapshot. The next Tick can
        // check readiness without repeating the expensive discovery scans.
        bPreparedTextureWaitCacheValid = true;
        bPreparedTextureWaitIsTrain = bTrainSnapshot;
        bPreparedTextureWaitIsDynamic = bDynamicSnapshot;
        bPreparedTextureWaitIsCab = bCabSnapshot;
        PreparedTextureWaitRevision = CurrentRevision;
        PreparedRequiredTextureIds = MoveTemp(RequiredTextureIds);

        UE_LOG(
            LogTemp,
            Display,
            TEXT("[OpenBVE Textures] Waiting for %d current-snapshot textures; cached the required set."),
            MissingRequiredTextureCount);

        return;
    }

    if (bTrainSnapshot && !bInitialTrainSnapshotImported)
    {
        InitialTrainRequiredTextureIds = RequiredTextureIds;
    }

    const double SnapshotBuildStartSeconds = FPlatformTime::Seconds();
    TSet<int32> SnapshotInstanceIds;

    int32 InteriorInstancesInSnapshot = 0;
    int32 ExistingInteriorInstances = 0;
    int32 NewlyCreatedInteriorComponents = 0;
    int32 DayNightBlendInstanceCount = 0;
    double MinDayNightBlend = 255.0;
    double MaxDayNightBlend = 0.0;
    int32 DayNightBlendDebugCount = 0;

    // Build each mesh's converted geometry only once per snapshot.
    TMap<int32, TMap<int32, FOpenBVESectionBuildData>>
        SnapshotSectionCache;

    // Reuse material instances for repeated mesh/material combinations.
    TMap<FIntPoint, TObjectPtr<UMaterialInstanceDynamic>>
        SnapshotMaterialCache;

    // Remove one dynamic ISMC instance and repair all shifted indices in its group.
    auto RemoveDynamicInstance = [this](int32 InstanceId)
    {
        const FDynamicInstanceLocation* Location = DynamicInstanceLocations.Find(InstanceId);
        if (!Location) return;
        const FDynamicInstanceGroupKey Key = Location->Group;
        const int32 RemovedIndex = Location->InstanceIndex;
        UInstancedStaticMeshComponent* Component = DynamicInstanceGroups.FindRef(Key).Get();
        if (IsValid(Component) && RemovedIndex >= 0 && RemovedIndex < Component->GetInstanceCount())
        {
            Component->RemoveInstance(RemovedIndex);
            for (TPair<int32, FDynamicInstanceLocation>& Pair : DynamicInstanceLocations)
            {
                if (Pair.Key != InstanceId && Pair.Value.Group == Key && Pair.Value.InstanceIndex > RemovedIndex)
                    --Pair.Value.InstanceIndex;
            }
            if (Component->GetInstanceCount() == 0)
            {
                Component->DestroyComponent();
                DynamicInstanceGroups.Remove(Key);
            }
        }
        DynamicInstanceLocations.Remove(InstanceId);
    };

    int32 InteriorFieldPresentCount = 0;
    int32 InteriorBoolReadCount = 0;
    int32 InteriorTrueCount = 0;

    int32 DebugMissingMesh = 0;
    int32 DebugMissingPosition = 0;
    int32 DebugInvalidInstance = 0;
    int32 DebugExistingComponent = 0;
    int32 DebugCreatedComponent = 0;

    // Break the initial snapshot build cost into measurable game-thread stages.
    double MeshGeometryConversionSeconds = 0.0;
    double ComponentCreationSeconds = 0.0;
    double MeshSectionCreationSeconds = 0.0;
    double MaterialSetupSeconds = 0.0;
    int32 NewProceduralComponents = 0;
    int32 CreatedMeshSections = 0;
    int32 MaterialSectionsProcessed = 0;

    for (const TSharedPtr<FJsonValue>& InstanceValue : *InstanceArray)
    {
        if (!InstanceValue.IsValid() || InstanceValue->Type != EJson::Object)
        {
            continue;
        }

        TSharedPtr<FJsonObject> Instance = InstanceValue->AsObject();

        double MeshIdNumber = INDEX_NONE;
        double InstanceIdNumber = INDEX_NONE;

        bool bIsInterior = false;
        bool bInteriorFieldRead = false;

        if (bTrainSnapshot && Instance.IsValid())
        {
            if (Instance->HasField(TEXT("isInterior")))
            {
                ++InteriorFieldPresentCount;
            }

            bInteriorFieldRead = Instance->TryGetBoolField(
                TEXT("isInterior"),
                bIsInterior);

            if (bInteriorFieldRead)
            {
                ++InteriorBoolReadCount;
            }

            if (bIsInterior)
            {
                ++InteriorTrueCount;
            }
        }

        if (!Instance.IsValid() ||
            !Instance->TryGetNumberField(TEXT("meshId"), MeshIdNumber) ||
            !Instance->TryGetNumberField(TEXT("instanceId"), InstanceIdNumber))
        {
            continue;
        }

        double DaytimeNighttimeBlend = 0.0;

        if (Instance->TryGetNumberField(
            TEXT("daytimeNighttimeBlend"),
            DaytimeNighttimeBlend))
        {
            MinDayNightBlend = FMath::Min(
                MinDayNightBlend,
                DaytimeNighttimeBlend);

            MaxDayNightBlend = FMath::Max(
                MaxDayNightBlend,
                DaytimeNighttimeBlend);

            ++DayNightBlendInstanceCount;
        }

        if (Instance->TryGetNumberField(
            TEXT("daytimeNighttimeBlend"),
            DaytimeNighttimeBlend))
        {
            if (DayNightBlendDebugCount < 5)
            {
                UE_LOG(
                    LogTemp,
                    Verbose,
                    TEXT("[OpenBVE DayNight Debug] Instance=%d | Blend=%f"),
                    static_cast<int32>(InstanceIdNumber),
                    DaytimeNighttimeBlend
                );

                ++DayNightBlendDebugCount;
            }
        }

        const int32 InstanceId =
            static_cast<int32>(InstanceIdNumber);

        SnapshotInstanceIds.Add(InstanceId);
        double DaytimeNighttimeBlendValue = 0.0;

        Instance->TryGetNumberField(
            TEXT("daytimeNighttimeBlend"),
            DaytimeNighttimeBlendValue);

        const float NightBlend = bTrainSnapshot
            ? FMath::Clamp(
                static_cast<float>(DaytimeNighttimeBlendValue) / 255.0f,
                0.0f,
                1.0f)
            : 0.0f;


        if (bTrainSnapshot && bIsInterior)
        {
            ++InteriorInstancesInSnapshot;
        }

        // An animated object may switch its current state to a different prototype
        // while retaining the same ObjectState identity. Rebuild its component
        // when the mesh ID changes; a transform-only update would leave stale geometry.
        TMap<int32, int32>& InstanceMeshIds =
            bTrainSnapshot ? TrainInstanceMeshIds : DynamicInstanceMeshIds;
        if (bDynamicSnapshot)
        {
            double CurrentCarIndex = -1.0;
            Instance->TryGetNumberField(TEXT("carIndex"), CurrentCarIndex);
            const FDynamicInstanceLocation* ExistingLocation = DynamicInstanceLocations.Find(InstanceId);
            const bool bGroupChanged = ExistingLocation &&
                (ExistingLocation->Group.MeshId != static_cast<int32>(MeshIdNumber) ||
                 ExistingLocation->Group.CarIndex != static_cast<int32>(CurrentCarIndex));
            if (bGroupChanged)
            {
                RemoveDynamicInstance(InstanceId);
                DynamicInstanceMeshIds.Remove(InstanceId);
            }
            if (DynamicInstanceLocations.Contains(InstanceId))
            {
                ++DebugExistingComponent;
                continue; // Its car-relative transform is refreshed in the placement pass.
            }
        }
        else if (bTrainSnapshot)
        {
            if (int32* PreviousMeshId = InstanceMeshIds.Find(InstanceId))
            {
                if (*PreviousMeshId != static_cast<int32>(MeshIdNumber))
                {
                    if (TObjectPtr<UProceduralMeshComponent>* Old =
                        TargetComponentsByInstanceId.Find(InstanceId))
                    {
                        if (IsValid(Old->Get()))
                        {
                            Old->Get()->DestroyComponent();
                            TargetComponents.Remove(Old->Get());
                            if (bTrainSnapshot)
                            {
                                ImportedTrainInteriorComponents.Remove(Old->Get());
                            }
                        }
                    }
                    TargetComponentsByInstanceId.Remove(InstanceId);
                    InstanceMeshIds.Remove(InstanceId);
                }
            }
        }

        if (TObjectPtr<UProceduralMeshComponent>* ExistingComponent =
            TargetComponentsByInstanceId.Find(InstanceId))
        {
            if (IsValid(ExistingComponent->Get()))
            {
                UProceduralMeshComponent* Component = ExistingComponent->Get();
                if (bTrainSnapshot)
                {
                    for (int32 MaterialIndex = 0;
                        MaterialIndex < Component->GetNumMaterials();
                        ++MaterialIndex)
                    {
                        UMaterialInstanceDynamic* ComponentMID =
                            Cast<UMaterialInstanceDynamic>(
                                Component->GetMaterial(MaterialIndex));

                        if (ComponentMID)
                        {
                            ComponentMID->SetScalarParameterValue(
                                TEXT("OpenBVENightBlend"),
                                NightBlend);
                        }
                    }
                }
                // Update the existing component's position from the latest snapshot.
                // This is important because train objects move between snapshots.
                
                
                {
                    TArray<double> PositionValues;
                    TArray<double> ModelMatrixValues;

                    const bool bHasModelMatrix =
                        ReadNumberArray(
                            Instance,
                            TEXT("modelMatrix"),
                            ModelMatrixValues) &&
                        ModelMatrixValues.Num() >= 16;

                    FVector OpenBVEPosition = FVector::ZeroVector;
                    bool bHasPosition = false;

                    // ObjectState.ModelMatrix is the world-space transform. OpenBVE applies
                    // Camera.TranslationMatrix later during rendering; WorldPosition can
                    // be camera-dependent for some animated objects.
                    if (bHasModelMatrix)
                    {
                        OpenBVEPosition = FVector(
                            ModelMatrixValues[12],
                            ModelMatrixValues[13],
                            -ModelMatrixValues[14]);
                        bHasPosition = true;
                    }
                    else if (ReadNumberArray(
                        Instance,
                        TEXT("worldPosition"),
                        PositionValues) &&
                        PositionValues.Num() >= 3)
                    {
                        OpenBVEPosition = FVector(
                            PositionValues[0],
                            PositionValues[1],
                            PositionValues[2]);
                        bHasPosition = true;
                    }
                    else if (ReadNumberArray(
                        Instance,
                        TEXT("worldPosition"),
                        PositionValues) &&
                        PositionValues.Num() >= 3)
                    {
                        OpenBVEPosition = FVector(
                            PositionValues[0],
                            PositionValues[1],
                            PositionValues[2]);
                        bHasPosition = true;
                    }

                    // Cab geometry is parented to the train actor. Interpret the
                    // exported position in train-local space, then let the parent
                    // carry it with the train independently of the camera.
                    if (bTrainSnapshot && bIsInterior && IsValid(TrainActor) &&
                        IsValid(TrainActor->GetRootComponent()))
                    {
                        if (Component->GetAttachParent() != TrainActor->GetRootComponent() &&
                            !IsCarAnchor(Component->GetAttachParent()))
                        {
                            Component->AttachToComponent(
                                TrainActor->GetRootComponent(),
                                FAttachmentTransformRules::KeepWorldTransform);
                        }
                        if (bHasPosition)
                        {
                            // The exported modelMatrix translation is already in
                            // OpenBVE world coordinates. Set it directly; applying
                            // the train actor transform here would add the train
                            // origin a second time. KeepWorldTransform preserves
                            // this world position while the parent carries the cab.
                            Component->SetWorldLocation(
                                ConvertOpenBVEPosition(OpenBVEPosition));
                        }
                    }
                    else if (bHasPosition)
                    {
                        Component->SetWorldLocation(
                            GetActorTransform().TransformPosition(
                                ConvertOpenBVEPosition(OpenBVEPosition)));
                    }

                    // Update the existing component's rotation.
                    if (bHasModelMatrix)
                    {
                    FMatrix SourceMatrix = FMatrix::Identity;

                    for (int32 Row = 0; Row < 4; ++Row)
                    {
                        for (int32 Column = 0; Column < 4; ++Column)
                        {
                            SourceMatrix.M[Row][Column] =
                                ModelMatrixValues[Row * 4 + Column];
                        }
                    }

                    // Position is handled separately through worldPosition.
                    SourceMatrix.M[3][0] = 0.0;
                    SourceMatrix.M[3][1] = 0.0;
                    SourceMatrix.M[3][2] = 0.0;

                    // OpenBVE (X,Y,Z) -> Unreal (Z,-X,Y).
                    const FMatrix AxisConversion(
                        FPlane(0, -1, 0, 0),
                        FPlane(0, 0, 1, 0),
                        FPlane(1, 0, 0, 0),
                        FPlane(0, 0, 0, 1));

                    FMatrix ConvertedMatrix =
                        AxisConversion.GetTransposed() *
                        SourceMatrix *
                        AxisConversion;

                    bool bHasInteriorAnimationMetadata = false;
                    if (bTrainSnapshot && bIsInterior)
                    {
                        FMatrix ReversedInteriorMatrix;
                        bool bRotatesAroundOpenBveX = false;
                        FVector ConvertedAnimationAxis = FVector::ZeroVector;
                        float AnimationAngleDegrees = 0.0f;
                        FMatrix ConvertedAnimatedMatrix = FMatrix::Identity;
                        FMatrix ConvertedFixedMatrix = FMatrix::Identity;
                        FString InteriorRotationFailureReason;
                        bHasInteriorAnimationMetadata =
                            TryAnalyzeInteriorAnimatedRotation(
                                Instance,
                                SourceMatrix,
                                AxisConversion,
                                ReversedInteriorMatrix,
                                bRotatesAroundOpenBveX,
                                ConvertedAnimationAxis,
                                AnimationAngleDegrees,
                                ConvertedAnimatedMatrix,
                                ConvertedFixedMatrix,
                                InteriorRotationFailureReason);

                        if (bHasInteriorAnimationMetadata)
                        {
                            ConvertedMatrix = ReversedInteriorMatrix;
                        }

                        const TArray<TSharedPtr<FJsonValue>>* AnimatedMatrixValues = nullptr;
                        const bool bAnimatedMatrixFieldPresent =
                            Instance.IsValid() &&
                            Instance->TryGetArrayField(
                                TEXT("animatedRotationMatrix"),
                                AnimatedMatrixValues) &&
                            AnimatedMatrixValues != nullptr;
                        const int32 AnimatedMatrixValueCount =
                            bAnimatedMatrixFieldPresent
                            ? AnimatedMatrixValues->Num()
                            : 0;
                        UE_LOG(
                            LogTemp,
                            Verbose,
                            TEXT("[OpenBVE Interior Axis Target] Path=Update Instance=%d Mesh=%d TrainSnapshot=%d Interior=%d AnimatedMatrixField=%d AnimatedMatrixValues=%d MetadataRead=%d Failure=%s"),
                            InstanceId,
                            static_cast<int32>(MeshIdNumber),
                            bTrainSnapshot ? 1 : 0,
                            bIsInterior ? 1 : 0,
                            bAnimatedMatrixFieldPresent ? 1 : 0,
                            AnimatedMatrixValueCount,
                            bHasInteriorAnimationMetadata ? 1 : 0,
                            bHasInteriorAnimationMetadata ? TEXT("none") : *InteriorRotationFailureReason);
                    }

                    FQuat ObjectRotation =
                        FTransform(ConvertedMatrix).GetRotation();

                    if (!(bTrainSnapshot && bIsInterior))
                    {
                        FRotator ObjectRotator = ObjectRotation.Rotator();
                        ObjectRotator.Pitch *= -1.0;
                        ObjectRotation = ObjectRotator.Quaternion();
                    }

                    // Preserve the snapshot's world orientation. When attached to
                    // the train, Unreal stores the equivalent train-local rotation.
                    Component->SetWorldRotation(
                        GetActorQuat() * ObjectRotation);
                }
                }

                // Keep the existing interior/exterior classification.
                if (bTrainSnapshot)
                {
                    if (bIsInterior)
                    {
                        ImportedTrainInteriorComponents.AddUnique(Component);
                        ++ExistingInteriorInstances;
                    }
                    else
                    {
                        ImportedTrainInteriorComponents.Remove(Component);
                    }
                }
            }
            ++DebugExistingComponent;
            continue;
        }

        const TSharedPtr<FJsonObject>* MeshPtr = MeshesById.Find(static_cast<int32>(MeshIdNumber));
        if (!MeshPtr || !MeshPtr->IsValid())
        {
            ++DebugMissingMesh;
            const int32 MissingMeshId = static_cast<int32>(MeshIdNumber);
            if (!LoggedMissingMeshIds.Contains(MissingMeshId) &&
                LoggedMissingMeshIds.Num() < 100)
            {
                LoggedMissingMeshIds.Add(MissingMeshId);
                UE_LOG(
                    LogTemp,
                    Warning,
                    TEXT("[OpenBVE Import Missing Mesh] Type=%s | Revision=%d | Instance=%d | Mesh=%d | CachedMeshCount=%d"),
                    bTrainSnapshot ? TEXT("TRAIN") : (bDynamicSnapshot ? TEXT("DYNAMIC") : TEXT("SCENERY")),
                    SnapshotRevision,
                    InstanceId,
                    MissingMeshId,
                    MeshesById.Num());
            }
            continue;
        }
        const TSharedPtr<FJsonObject> Mesh = *MeshPtr;

        TArray<double> PositionValues;
        if (!ReadNumberArray(Instance, TEXT("worldPosition"), PositionValues) ||
            PositionValues.Num() < 3)
        {
            ++DebugMissingPosition;
            continue;
        }

        const int32 CurrentMeshId =
            static_cast<int32>(MeshIdNumber);

        TMap<int32, FOpenBVESectionBuildData>* CachedSections =
            SnapshotSectionCache.Find(CurrentMeshId);

        if (!CachedSections)
        {
            const double GeometryConversionStartSeconds = FPlatformTime::Seconds();
            TArray<TArray<double>> SourceVertices;

            const TArray<TSharedPtr<FJsonValue>>* VertexArray =
                GetArrayField(Mesh, TEXT("vertices"));

            if (!VertexArray)
            {
                continue;
            }

            for (const TSharedPtr<FJsonValue>& VertexValue : *VertexArray)
            {
                TArray<double> Vertex;

                if (!ReadNumberArrayValue(VertexValue, Vertex))
                {
                    Vertex.Reset();
                }

                SourceVertices.Add(MoveTemp(Vertex));
            }

            const TArray<TSharedPtr<FJsonValue>>* FaceArray =
                GetArrayField(Mesh, TEXT("faces"));

            if (!FaceArray)
            {
                continue;
            }

            TMap<int32, FOpenBVESectionBuildData> Sections;

            for (const TSharedPtr<FJsonValue>& FaceValue : *FaceArray)
            {
                if (!FaceValue.IsValid() || FaceValue->Type != EJson::Object)
                {
                    continue;
                }

                TSharedPtr<FJsonObject> Face = FaceValue->AsObject();
                double MaterialIndexNumber = 0.0;
                Face->TryGetNumberField(TEXT("materialIndex"), MaterialIndexNumber);
                const int32 MaterialIndex = static_cast<int32>(MaterialIndexNumber);

                const TArray<TSharedPtr<FJsonValue>>* FaceVertices =
                    GetArrayField(Face, TEXT("vertices"));
                if (!FaceVertices || FaceVertices->Num() < 3)
                {
                    continue;
                }

                FOpenBVESectionBuildData& Section = Sections.FindOrAdd(MaterialIndex);

                struct FCorner
                {
                    int32 Index = INDEX_NONE;
                    FVector Normal = FVector::UpVector;
                };
                TArray<FCorner> Corners;

                for (const TSharedPtr<FJsonValue>& CornerValue : *FaceVertices)
                {
                    if (!CornerValue.IsValid() || CornerValue->Type != EJson::Object)
                    {
                        continue;
                    }

                    TSharedPtr<FJsonObject> CornerObject = CornerValue->AsObject();
                    double IndexNumber = INDEX_NONE;
                    CornerObject->TryGetNumberField(TEXT("index"), IndexNumber);

                    const TArray<TSharedPtr<FJsonValue>>* NormalArray =
                        GetArrayField(CornerObject, TEXT("normal"));

                    FVector Normal = FVector::UpVector;
                    if (NormalArray && NormalArray->Num() >= 3 &&
                        (*NormalArray)[0].IsValid() &&
                        (*NormalArray)[1].IsValid() &&
                        (*NormalArray)[2].IsValid())
                    {
                        Normal = FVector(
                            (*NormalArray)[0]->AsNumber(),
                            (*NormalArray)[1]->AsNumber(),
                            (*NormalArray)[2]->AsNumber());
                    }

                    Corners.Add({ static_cast<int32>(IndexNumber), Normal });
                }

                // OpenBVE serializes FaceFlags on every face. Interpret the
                // topology from those flags rather than guessing from corner count.
                // FaceTypeMask = 7; Face2Mask = 8 in OpenBVE's FaceFlags enum.
                double FaceFlagsNumber = 0.0;
                Face->TryGetNumberField(TEXT("flags"), FaceFlagsNumber);
                const int32 FaceFlags = static_cast<int32>(FaceFlagsNumber);
                const int32 FaceType = FaceFlags & 7;
                const bool bTwoSided = (FaceFlags & 8) != 0;

                auto AppendTriangle = [&](
                    const FCorner& A,
                    const FCorner& B,
                    const FCorner& C,
                    bool bInvertNormals = false)
                    {
                        FCorner TriangleCorners[3];
                        if (bReverseTriangleWinding)
                        {
                            TriangleCorners[0] = A;
                            TriangleCorners[1] = C;
                            TriangleCorners[2] = B;
                        }
                        else
                        {
                            TriangleCorners[0] = A;
                            TriangleCorners[1] = B;
                            TriangleCorners[2] = C;
                        }

                        for (const FCorner& Corner : TriangleCorners)
                        {
                            if (!SourceVertices.IsValidIndex(Corner.Index) ||
                                SourceVertices[Corner.Index].Num() < 3)
                            {
                                return; // Reject the whole triangle; never leave partial indices.
                            }
                        }

                        const int32 FirstIndex = Section.Vertices.Num();
                        for (const FCorner& Corner : TriangleCorners)
                        {
                            const FVector CornerNormal =
                                bInvertNormals ? -Corner.Normal : Corner.Normal;
                            AddFaceCorner(
                                Corner.Index,
                                SourceVertices,
                                CornerNormal,
                                OpenBVEUnitsToCentimeters,
                                bInvertOpenBVEHorizontalAxis,
                                Section.Vertices,
                                Section.Normals,
                                Section.UVs,
                                Section.Tangents,
                                Section.Colors);
                        }

                        if (Section.Vertices.Num() == FirstIndex + 3)
                        {
                            Section.Triangles.Add(FirstIndex);
                            Section.Triangles.Add(FirstIndex + 1);
                            Section.Triangles.Add(FirstIndex + 2);
                        }
                    };

                auto AppendFaceTriangle = [&](
                    const FCorner& A,
                    const FCorner& B,
                    const FCorner& C)
                    {
                        AppendTriangle(A, B, C);
                        if (bTwoSided)
                        {
                            // Face2 disables back-face culling in OpenBVE. Procedural
                            // mesh sections use one-sided materials, so emit the
                            // opposite winding with reversed normals explicitly.
                            AppendTriangle(A, C, B, true);
                        }
                    };

                const int32 CornerCount = Corners.Num();
                switch (FaceType)
                {
                case 1: // FaceFlags.Triangles: independent groups of three.
                    for (int32 I = 0; I + 2 < CornerCount; I += 3)
                    {
                        AppendFaceTriangle(Corners[I], Corners[I + 1], Corners[I + 2]);
                    }
                    if ((CornerCount % 3) != 0)
                    {
                        UE_LOG(LogTemp, Verbose,
                            TEXT("[OpenBVE Face Topology] Ignoring %d trailing corner(s) in Triangles face (mesh %d, flags %d)."),
                            CornerCount % 3, CurrentMeshId, FaceFlags);
                    }
                    break;

                case 2: // FaceFlags.TriangleStrip: alternate winding per triangle.
                    for (int32 I = 0; I + 2 < CornerCount; ++I)
                    {
                        if ((I & 1) == 0)
                        {
                            AppendFaceTriangle(Corners[I], Corners[I + 1], Corners[I + 2]);
                        }
                        else
                        {
                            AppendFaceTriangle(Corners[I + 1], Corners[I], Corners[I + 2]);
                        }
                    }
                    break;

                case 3: // FaceFlags.Quads: independent groups of four.
                    for (int32 I = 0; I + 3 < CornerCount; I += 4)
                    {
                        AppendFaceTriangle(Corners[I], Corners[I + 1], Corners[I + 2]);
                        AppendFaceTriangle(Corners[I], Corners[I + 2], Corners[I + 3]);
                    }
                    if ((CornerCount % 4) != 0)
                    {
                        UE_LOG(LogTemp, Verbose,
                            TEXT("[OpenBVE Face Topology] Ignoring %d trailing corner(s) in Quads face (mesh %d, flags %d)."),
                            CornerCount % 4, CurrentMeshId, FaceFlags);
                    }
                    break;

                case 4: // FaceFlags.QuadStrip: each new pair adds one quad.
                    for (int32 I = 0; I + 3 < CornerCount; I += 2)
                    {
                        // OpenGL quad-strip order is 0,1,3,2 for each quad.
                        AppendFaceTriangle(Corners[I], Corners[I + 1], Corners[I + 3]);
                        AppendFaceTriangle(Corners[I], Corners[I + 3], Corners[I + 2]);
                    }
                    if (CornerCount < 4 || (CornerCount % 2) != 0)
                    {
                        UE_LOG(LogTemp, Verbose,
                            TEXT("[OpenBVE Face Topology] Incomplete QuadStrip face (corners %d, mesh %d, flags %d)."),
                            CornerCount, CurrentMeshId, FaceFlags);
                    }
                    break;

                case 0: // FaceFlags.Polygon
                case 5: // FaceFlags.NotSet is treated as a polygon by OpenBVE.
                default: // Unknown/reserved types retain the polygon fallback.
                    for (int32 I = 1; I + 1 < CornerCount; ++I)
                    {
                        AppendFaceTriangle(Corners[0], Corners[I], Corners[I + 1]);
                    }
                    break;
                }
            }
            CachedSections = &SnapshotSectionCache.Add(
                CurrentMeshId,
                MoveTemp(Sections));

            MeshGeometryConversionSeconds +=
                FPlatformTime::Seconds() - GeometryConversionStartSeconds;
        }

        TMap<int32, FOpenBVESectionBuildData>& Sections = *CachedSections;

        const bool bBuildDynamicStaticMesh = bDynamicSnapshot &&
            !IsValid(DynamicStaticMeshesById.FindRef(CurrentMeshId).Get()) &&
            !FailedDynamicStaticMeshIds.Contains(CurrentMeshId);
        UProceduralMeshComponent* ProcMesh = nullptr;
        if (!bDynamicSnapshot || bBuildDynamicStaticMesh)
        {
            const double ComponentCreationStartSeconds = FPlatformTime::Seconds();
            ProcMesh = NewObject<UProceduralMeshComponent>(this, UProceduralMeshComponent::StaticClass(), NAME_None, RF_Transactional);
            if (!ProcMesh) continue;
            ProcMesh->SetupAttachment(RootComponent);
            ProcMesh->SetMobility(EComponentMobility::Movable);
            ProcMesh->SetCollisionEnabled(ECollisionEnabled::NoCollision);
            ProcMesh->bUseAsyncCooking = false;
            ProcMesh->bVisibleInRayTracing = false;
            ProcMesh->RegisterComponent();
            ComponentCreationSeconds += FPlatformTime::Seconds() - ComponentCreationStartSeconds;
            ++NewProceduralComponents;
        }

        TArray<int32> SortedMaterialIndices;
        Sections.GetKeys(SortedMaterialIndices);
        SortedMaterialIndices.Sort();

        for (int32 MaterialIndex : SortedMaterialIndices)
        {
            FOpenBVESectionBuildData& Section = Sections.FindChecked(MaterialIndex);
            if (Section.Triangles.Num() < 3)
            {
                continue;
            }

            if (bDynamicSnapshot && !bBuildDynamicStaticMesh)
            {
                continue; // The shared static mesh already contains this geometry/material layout.
            }

            FString ValidationFailure;
            if (!ValidateProcMeshSection(Section, ValidationFailure))
            {
                UE_LOG(LogTemp, Error,
                    TEXT("[OpenBVE Mesh Validation] Rejecting section | Snapshot=%s | Revision=%d | Mesh=%d | Material=%d | Instance=%d | Reason=%s"),
                    bTrainSnapshot ? TEXT("TRAIN") : TEXT("SCENERY"),
                    SnapshotRevision,
                    CurrentMeshId,
                    MaterialIndex,
                    static_cast<int32>(InstanceIdNumber),
                    *ValidationFailure);
                continue;
            }

            UE_LOG(LogTemp, Verbose,
                TEXT("[OpenBVE Mesh Validation] Section accepted | Snapshot=%s | Revision=%d | Mesh=%d | Material=%d | Instance=%d | Vertices=%d | Triangles=%d"),
                bTrainSnapshot ? TEXT("TRAIN") : TEXT("SCENERY"),
                SnapshotRevision,
                CurrentMeshId,
                MaterialIndex,
                static_cast<int32>(InstanceIdNumber),
                Section.Vertices.Num(),
                Section.Triangles.Num() / 3);

            const double MeshSectionStartSeconds = FPlatformTime::Seconds();
            ProcMesh->CreateMeshSection(
                MaterialIndex,
                Section.Vertices,
                Section.Triangles,
                Section.Normals,
                Section.UVs,
                Section.Colors,
                Section.Tangents,
                false);
            MeshSectionCreationSeconds +=
                FPlatformTime::Seconds() - MeshSectionStartSeconds;
            ++CreatedMeshSections;

            const double MaterialSetupStartSeconds = FPlatformTime::Seconds();
            const TArray<TSharedPtr<FJsonValue>>* Materials =
                GetArrayField(Mesh, TEXT("materials"));
            if (Materials && Materials->IsValidIndex(MaterialIndex) &&
                (*Materials)[MaterialIndex].IsValid() &&
                (*Materials)[MaterialIndex]->Type == EJson::Object)
            {
                const FLinearColor Color =
                    ReadMaterialColor((*Materials)[MaterialIndex]->AsObject());

                TSharedPtr<FJsonObject> MaterialObject =
                    (*Materials)[MaterialIndex]->AsObject();

                double BlendModeValue = 0.0;
                double FlagsValue = 0.0;

                MaterialObject->TryGetNumberField(
                    TEXT("blendMode"),
                    BlendModeValue);

                MaterialObject->TryGetNumberField(
                    TEXT("flags"),
                    FlagsValue);

                FString DaytimeTextureId;

                MaterialObject->TryGetStringField(
                    TEXT("daytimeTextureId"),
                    DaytimeTextureId);

                FString NighttimeTextureId;

                MaterialObject->TryGetStringField(
                    TEXT("nighttimeTextureId"),
                    NighttimeTextureId);

                const bool bIsAdditive =
                    static_cast<int32>(BlendModeValue) == 1;

                // OpenBVE's emissive flag is preferred, but some exported
                // materials carry a non-black emissiveColor with Flags == 0.
                TArray<double> EmissiveValues;
                const bool bHasEmissiveColor =
                    ReadNumberArray(
                        MaterialObject,
                        TEXT("emissiveColor"),
                        EmissiveValues);

                const bool bHasNonBlackEmissiveColor =
                    bHasEmissiveColor &&
                    EmissiveValues.Num() >= 3 &&
                    (EmissiveValues[0] > 0.0 ||
                     EmissiveValues[1] > 0.0 ||
                     EmissiveValues[2] > 0.0);

                const bool bHasEmissiveFlag =
                    (static_cast<int32>(FlagsValue) & 1) != 0;
                const bool bIsEmissive =
                    bHasEmissiveFlag || bHasNonBlackEmissiveColor;

                UE_LOG(
                    LogTemp,
                    Verbose,
                    TEXT("[OpenBVE Emissive Detection] Mesh %d | Material %d | Flag: %s | NonBlackColor: %s | IsEmissive: %s"),
                    static_cast<int32>(MeshIdNumber),
                    MaterialIndex,
                    bHasEmissiveFlag ? TEXT("true") : TEXT("false"),
                    bHasNonBlackEmissiveColor ? TEXT("true") : TEXT("false"),
                    bIsEmissive ? TEXT("true") : TEXT("false"));

                const bool bHasMaterialAlpha =
                    Color.A < 0.999f;

                const bool bHasDaytimeTexture =
                    !DaytimeTextureId.IsEmpty();

                // OpenBVE MaterialFlags::DisableTextureAlpha = 16
                const bool bDisableTextureAlpha =
                    (static_cast<int32>(FlagsValue) & 16) != 0;

                const FOpenBVETexturePixels* TexturePixels =
                    bHasDaytimeTexture
                    ? DecodedTextures.Find(DaytimeTextureId)
                    : nullptr;

                const bool bUseTextureAlpha =
                    bHasDaytimeTexture &&
                    !bDisableTextureAlpha &&
                    TexturePixels &&
                    TexturePixels->bHasTransparency;

                UMaterialInterface* ParentMaterial = nullptr;

                if (bIsAdditive && IsValid(AdditiveMaterialTemplate))
                {
                    // Additive materials retain their dedicated blend-mode template.
                    ParentMaterial = AdditiveMaterialTemplate.Get();
                }
                else if (bTrainSnapshot && (bIsEmissive ||
                    (!DaytimeTextureId.IsEmpty() &&
                        !NighttimeTextureId.IsEmpty() &&
                        DaytimeTextureId == NighttimeTextureId)))
                {
                    // When day and night use the same texture, retain the
                    // original unlit appearance. Different day/night textures
                    // use the lit branch below so received shadows affect the blend.
                    if (bHasMaterialAlpha &&
                        IsValid(TranslucentUnlitMaterialTemplate))
                    {
                        ParentMaterial = TranslucentUnlitMaterialTemplate.Get();
                    }
                    else if (bUseTextureAlpha &&
                        IsValid(MaskedUnlitMaterialTemplate))
                    {
                        ParentMaterial = MaskedUnlitMaterialTemplate.Get();
                    }
                    else if (IsValid(UnlitMaterialTemplate))
                    {
                        ParentMaterial = UnlitMaterialTemplate.Get();
                    }
                    else if (bUseTextureAlpha &&
                        IsValid(MaskedDitherMaterialTemplate))
                    {
                        ParentMaterial = MaskedDitherMaterialTemplate.Get();
                    }
                    else if ((bHasMaterialAlpha || bUseTextureAlpha) &&
                        IsValid(TranslucentMaterialTemplate))
                    {
                        ParentMaterial = TranslucentMaterialTemplate.Get();
                    }
                    else if (IsValid(TexturedMaterialTemplate))
                    {
                        ParentMaterial = TexturedMaterialTemplate.Get();
                    }
                }
                else if (bTrainSnapshot)
                {
                    // Train faces without a nighttime texture remain lit and
                    // Train faces with different day/night textures, and faces
                    // without a nighttime texture, remain lit and receive shadows.
                    if (bUseTextureAlpha &&
                        IsValid(MaskedDitherMaterialTemplate))
                    {
                        ParentMaterial = MaskedDitherMaterialTemplate.Get();
                    }
                    else if ((bHasMaterialAlpha || bUseTextureAlpha) &&
                        IsValid(TranslucentMaterialTemplate))
                    {
                        ParentMaterial = TranslucentMaterialTemplate.Get();
                    }
                    else if (IsValid(TexturedMaterialTemplate))
                    {
                        ParentMaterial = TexturedMaterialTemplate.Get();
                    }
                }
                else if (
                    bIsEmissive &&
                    bUseTextureAlpha &&
                    IsValid(MaskedUnlitMaterialTemplate))
                {
                    // Emissive scenery faces with texture alpha need unlit shading
                    // and the masked/dithered alpha test.
                    ParentMaterial = MaskedUnlitMaterialTemplate.Get();
                }
                else if (
                    bIsEmissive &&
                    !bHasMaterialAlpha &&
                    !bUseTextureAlpha &&
                    IsValid(UnlitMaterialTemplate))
                {
                    // Opaque emissive scenery bypasses scene lighting.
                    ParentMaterial = UnlitMaterialTemplate.Get();
                }
                else if (
                    bUseTextureAlpha &&
                    IsValid(MaskedDitherMaterialTemplate))
                {
                    ParentMaterial = MaskedDitherMaterialTemplate.Get();
                }
                else if (
                    (bHasMaterialAlpha || bUseTextureAlpha) &&
                    IsValid(TranslucentMaterialTemplate))
                {
                    ParentMaterial = TranslucentMaterialTemplate.Get();
                }
                else if (IsValid(TexturedMaterialTemplate))
                {
                    ParentMaterial = TexturedMaterialTemplate.Get();
                }

                // Dithered masking suits cut-outs only. Where much of a texture is partly
                // see-through it shows as dots, so blend those instead.
                if (!bTrainSnapshot && bUseTextureAlpha && (bHasMaterialAlpha ||
                    TexturePixels->SemiTransparentPixelCount >
                    static_cast<int64>(TexturePixels->Width) * TexturePixels->Height / 20))
                {
                    if (ParentMaterial == MaskedDitherMaterialTemplate.Get() &&
                        IsValid(TranslucentMaterialTemplate))
                    {
                        ParentMaterial = TranslucentMaterialTemplate.Get();
                    }
                    else if (ParentMaterial == MaskedUnlitMaterialTemplate.Get() &&
                        IsValid(TranslucentUnlitMaterialTemplate))
                    {
                        ParentMaterial = TranslucentUnlitMaterialTemplate.Get();
                    }
                }

                if (!IsValid(ParentMaterial))
                {
                    ParentMaterial = UMaterial::GetDefaultMaterial(MD_Surface);
                }

                const TCHAR* SelectedMaterialTemplate =
                    ParentMaterial == MaskedUnlitMaterialTemplate.Get() ? TEXT("MaskedUnlit") :
                    ParentMaterial == UnlitMaterialTemplate.Get() ? TEXT("Unlit") :
                    ParentMaterial == MaskedDitherMaterialTemplate.Get() ? TEXT("MaskedDither") :
                    ParentMaterial == TranslucentMaterialTemplate.Get() ? TEXT("Translucent") :
                    ParentMaterial == AdditiveMaterialTemplate.Get() ? TEXT("Additive") :
                    ParentMaterial == TexturedMaterialTemplate.Get() ? TEXT("Textured") :
                    TEXT("Default");

                UE_LOG(
                    LogTemp,
                    Verbose,
                    TEXT("[OpenBVE Material Selection] Mesh %d | Material %d | Train: %s | DayTexture: %s | NightTexture: %s | DayDecoded: %s | AlphaKnown: %s | Alpha: Opaque=%d Transparent=%d Semi=%d | Emissive: %s | TextureAlpha: %s | MaterialAlpha: %s | Template: %s"),
                    static_cast<int32>(MeshIdNumber),
                    MaterialIndex,
                    bTrainSnapshot ? TEXT("true") : TEXT("false"),
                    DaytimeTextureId.IsEmpty() ? TEXT("<none>") : *DaytimeTextureId,
                    NighttimeTextureId.IsEmpty() ? TEXT("<none>") : *NighttimeTextureId,
                    TexturePixels ? TEXT("true") : TEXT("false"),
                    TexturePixels ? TEXT("true") : TEXT("false"),
                    TexturePixels ? TexturePixels->OpaquePixelCount : 0,
                    TexturePixels ? TexturePixels->TransparentPixelCount : 0,
                    TexturePixels ? TexturePixels->SemiTransparentPixelCount : 0,
                    bIsEmissive ? TEXT("true") : TEXT("false"),
                    bUseTextureAlpha ? TEXT("true") : TEXT("false"),
                    bHasMaterialAlpha ? TEXT("true") : TEXT("false"),
                    SelectedMaterialTemplate);

                if (bIsEmissive && bUseTextureAlpha &&
                    !IsValid(MaskedUnlitMaterialTemplate))
                {
                    UE_LOG(
                        LogTemp,
                        Warning,
                        TEXT("[OpenBVE Materials] Emissive alpha material Mesh %d Material %d has no MaskedUnlitMaterialTemplate assigned; falling back to the regular masked template."),
                        static_cast<int32>(MeshIdNumber),
                        MaterialIndex);
                }

                const FIntPoint MaterialKey(CurrentMeshId, MaterialIndex);

                TObjectPtr<UMaterialInstanceDynamic>* CachedMID =
                    SnapshotMaterialCache.Find(MaterialKey);

                UMaterialInstanceDynamic* MID =
                    CachedMID ? CachedMID->Get() : nullptr;

                const bool bNeedsMaterialSetup = (MID == nullptr);

                if (bNeedsMaterialSetup)
                {
                    MID = UMaterialInstanceDynamic::Create(ParentMaterial, this);
                }

                if (MID && bNeedsMaterialSetup)
                
                {
                    MID->SetVectorParameterValue(TEXT("BaseColor"), Color);
                    MID->SetVectorParameterValue(TEXT("Color"), Color);
                    MID->SetScalarParameterValue(
                        TEXT("Opacity"),
                        Color.A);

                    MID->SetScalarParameterValue(
                        TEXT("UseTextureAlpha"),
                        bUseTextureAlpha ? 1.0f : 0.0f);


                    if (bHasEmissiveColor && EmissiveValues.Num() >= 4)
                    {
                        UE_LOG(
                            LogTemp,
                            Verbose,
                            TEXT("[OpenBVE Emissive] Mesh %d | Material %d | RGBA: %d, %d, %d, %d"),
                            static_cast<int32>(MeshIdNumber),
                            MaterialIndex,
                            static_cast<int32>(EmissiveValues[0]),
                            static_cast<int32>(EmissiveValues[1]),
                            static_cast<int32>(EmissiveValues[2]),
                            static_cast<int32>(EmissiveValues[3])
                        );
                    }
                   


                    FLinearColor EmissiveColor = FLinearColor::Black;

                    if (bIsEmissive &&
                        bHasEmissiveColor &&
                        EmissiveValues.Num() >= 3)
                    {
                        EmissiveColor = FLinearColor(
                            EmissiveValues[0] / 255.0,
                            EmissiveValues[1] / 255.0,
                            EmissiveValues[2] / 255.0,
                            1.0
                        );
                    }

                    MID->SetVectorParameterValue(
                        TEXT("EmissiveColor"),
                        EmissiveColor);
                    UE_LOG(
                        LogTemp,
                        Display,
                        TEXT(
                            "[OpenBVE Material Properties] "
                            "Mesh %d | Material %d | "
                            "Alpha: %.3f | Flags: %d | BlendMode: %d"
                        ),
                        static_cast<int32>(MeshIdNumber),
                        MaterialIndex,
                        Color.A,
                        static_cast<int32>(FlagsValue),
                        static_cast<int32>(BlendModeValue)
                    );
                    if (MaterialObject->TryGetStringField(
                        TEXT("daytimeTextureId"),
                        DaytimeTextureId))
                    {
                        if (!DaytimeTextureId.IsEmpty())
                        {
                            TObjectPtr<UTexture2D>* ExistingTexture =
                                CreatedTextures.Find(DaytimeTextureId);

                            if (ExistingTexture && IsValid(ExistingTexture->Get()) && IsTextureResourceReady(DaytimeTextureId))
                            {
                                MID->SetTextureParameterValue(
                                    TextureParameterName,
                                    ExistingTexture->Get());
                            }
                            else
                            {
                                PendingTextureMaterials.FindOrAdd(
                                    DaytimeTextureId).Add(MID);
                            }
                        }

                        // A train face without a nighttime texture must use
                        // its daytime texture for both sides of the night blend.
                        if (bTrainSnapshot &&
                            !DaytimeTextureId.IsEmpty())
                        {
                            TObjectPtr<UTexture2D>* DayTexture =
                                CreatedTextures.Find(DaytimeTextureId);

                            if (DayTexture && IsValid(DayTexture->Get()) && IsTextureResourceReady(DaytimeTextureId))
                            {
                                MID->SetTextureParameterValue(
                                    NightTextureParameterName,
                                    DayTexture->Get());
                                UE_LOG(
                                    LogTemp,
                                    Verbose,
                                    TEXT("[OpenBVE Materials] Applied daytime texture %s as nighttime fallback immediately."),
                                    *DaytimeTextureId);
                            }
                            else
                            {
                                PendingNightTextureFallbackMaterials.FindOrAdd(
                                    DaytimeTextureId).AddUnique(MID);
                            }
                        }
                    }
                    if (!NighttimeTextureId.IsEmpty() &&
                        !FailedTextureIds.Contains(NighttimeTextureId))
                    {
                        TObjectPtr<UTexture2D>* ExistingNightTexture =
                            CreatedTextures.Find(NighttimeTextureId);

                        if (ExistingNightTexture &&
                            IsValid(ExistingNightTexture->Get()) &&
                            IsTextureResourceReady(NighttimeTextureId))
                        {
                            MID->SetTextureParameterValue(
                                NightTextureParameterName,
                                ExistingNightTexture->Get());
                        }
                        else
                        {
                            PendingNightTextureMaterials.FindOrAdd(
                                NighttimeTextureId).Add(MID);
                        }
                    }

                    SnapshotMaterialCache.Add(MaterialKey, MID);
                }
                if (MID)
                {
                    if (bTrainSnapshot)
                    {
                        // A dynamic material instance cannot be the parent of
                        // another dynamic material instance. Create the per-component
                        // instance from the original base material instead.
                        UMaterialInstanceDynamic* ComponentMID =
                            UMaterialInstanceDynamic::Create(ParentMaterial, ProcMesh);

                        if (ComponentMID)
                        {
                            // Copy the material parameters configured on the cached MID.
                            ComponentMID->SetVectorParameterValue(TEXT("BaseColor"), Color);
                            ComponentMID->SetVectorParameterValue(TEXT("Color"), Color);
                            ComponentMID->SetScalarParameterValue(TEXT("Opacity"), Color.A);
                            ComponentMID->SetScalarParameterValue(
                                TEXT("UseTextureAlpha"),
                                bUseTextureAlpha ? 1.0f : 0.0f);
                            ComponentMID->SetScalarParameterValue(
                                TEXT("OpenBVENightBlend"),
                                NightBlend);

                            // Preserve the OpenBVE emissive material flag and color.
                            TArray<double> ComponentEmissiveValues;
                            const bool bHasComponentEmissiveColor =
                                ReadNumberArray(
                                    MaterialObject,
                                    TEXT("emissiveColor"),
                                    ComponentEmissiveValues);

                            const bool bComponentHasNonBlackEmissiveColor =
                                bHasComponentEmissiveColor &&
                                ComponentEmissiveValues.Num() >= 3 &&
                                (ComponentEmissiveValues[0] > 0.0 ||
                                 ComponentEmissiveValues[1] > 0.0 ||
                                 ComponentEmissiveValues[2] > 0.0);

                            const bool bComponentIsEmissive =
                                (static_cast<int32>(FlagsValue) & 1) != 0 ||
                                bComponentHasNonBlackEmissiveColor;

                            UE_LOG(
                                LogTemp,
                                Verbose,
                                TEXT("[OpenBVE Emissive Detection] Component Mesh %d | Material %d | Flag: %s | NonBlackColor: %s | IsEmissive: %s"),
                                static_cast<int32>(CurrentMeshId),
                                MaterialIndex,
                                ((static_cast<int32>(FlagsValue) & 1) != 0) ? TEXT("true") : TEXT("false"),
                                bComponentHasNonBlackEmissiveColor ? TEXT("true") : TEXT("false"),
                                bComponentIsEmissive ? TEXT("true") : TEXT("false"));

                            FLinearColor ComponentEmissiveColor = FLinearColor::Black;
                            if (bComponentIsEmissive &&
                                bHasComponentEmissiveColor &&
                                ComponentEmissiveValues.Num() >= 3)
                            {
                                ComponentEmissiveColor = FLinearColor(
                                    ComponentEmissiveValues[0] / 255.0,
                                    ComponentEmissiveValues[1] / 255.0,
                                    ComponentEmissiveValues[2] / 255.0,
                                    1.0);
                            }

                            ComponentMID->SetVectorParameterValue(
                                TEXT("EmissiveColor"),
                                ComponentEmissiveColor);

                            // Apply textures that are already available, or register
                            // this component MID for the asynchronous texture arrival.
                            if (!DaytimeTextureId.IsEmpty())
                            {
                                if (TObjectPtr<UTexture2D>* ExistingTexture =
                                    CreatedTextures.Find(DaytimeTextureId))
                                {
                                    if (IsValid(ExistingTexture->Get()) && IsTextureResourceReady(DaytimeTextureId))
                                    {
                                        ComponentMID->SetTextureParameterValue(
                                            TextureParameterName,
                                            ExistingTexture->Get());
                                    }
                                }
                                else
                                {
                                    PendingTextureMaterials.FindOrAdd(
                                        DaytimeTextureId).AddUnique(ComponentMID);
                                }

                                // If there is no night texture, mirror the daytime
                                // texture into the night slot, including deferred loads.
                                if (bTrainSnapshot)
                                {
                                    TObjectPtr<UTexture2D>* DayTexture =
                                        CreatedTextures.Find(DaytimeTextureId);

                                    if (DayTexture && IsValid(DayTexture->Get()) && IsTextureResourceReady(DaytimeTextureId))
                                    {
                                        ComponentMID->SetTextureParameterValue(
                                            NightTextureParameterName,
                                            DayTexture->Get());
                                        UE_LOG(
                                            LogTemp,
                                            Verbose,
                                            TEXT("[OpenBVE Materials] Applied daytime texture %s as nighttime fallback immediately."),
                                            *DaytimeTextureId);
                                    }
                                    else
                                    {
                                        PendingNightTextureFallbackMaterials.FindOrAdd(
                                            DaytimeTextureId).AddUnique(ComponentMID);
                                    }
                                }
                            }



                            if (!NighttimeTextureId.IsEmpty() &&
                                !FailedTextureIds.Contains(NighttimeTextureId))
                            {
                                if (TObjectPtr<UTexture2D>* ExistingNightTexture =
                                    CreatedTextures.Find(NighttimeTextureId))
                                {
                                    if (IsValid(ExistingNightTexture->Get()) && IsTextureResourceReady(NighttimeTextureId))
                                    {
                                        ComponentMID->SetTextureParameterValue(
                                            NightTextureParameterName,
                                            ExistingNightTexture->Get());
                                    }
                                }
                                else
                                {
                                    PendingNightTextureMaterials.FindOrAdd(
                                        NighttimeTextureId).AddUnique(ComponentMID);
                                }
                            }

                            ProcMesh->SetMaterial(
                                MaterialIndex,
                                ComponentMID);
                        }
                        else
                        {
                            ProcMesh->SetMaterial(MaterialIndex, MID);
                        }
                    }
                    else
                    {
                        ProcMesh->SetMaterial(MaterialIndex, MID);

                        // Dynamic objects use this MID as the source material
                        // for the shared runtime UStaticMesh. Record whether
                        // both texture references are already resolved or are
                        // waiting in the asynchronous binding queues.
                        if (bDynamicSnapshot)
                        {
                            const TObjectPtr<UTexture2D>* DayTexture =
                                DaytimeTextureId.IsEmpty()
                                    ? nullptr
                                    : CreatedTextures.Find(DaytimeTextureId);
                            const TObjectPtr<UTexture2D>* NightTexture =
                                NighttimeTextureId.IsEmpty()
                                    ? nullptr
                                    : CreatedTextures.Find(NighttimeTextureId);

                            const TArray<UMaterialInstanceDynamic*>* PendingDay =
                                DaytimeTextureId.IsEmpty()
                                    ? nullptr
                                    : PendingTextureMaterials.Find(DaytimeTextureId);
                            const TArray<UMaterialInstanceDynamic*>* PendingNight =
                                NighttimeTextureId.IsEmpty()
                                    ? nullptr
                                    : PendingNightTextureMaterials.Find(NighttimeTextureId);

                            const bool bDayReady =
                                DayTexture && IsValid(DayTexture->Get());
                            const bool bNightReady =
                                NightTexture && IsValid(NightTexture->Get());
                            const bool bDayQueued =
                                PendingDay && PendingDay->Contains(MID);
                            const bool bNightQueued =
                                PendingNight && PendingNight->Contains(MID);

                            UE_LOG(
                                LogTemp,
                                Display,
                                TEXT("[OpenBVE Dynamic Material] Mesh=%d Slot=%d MID=%s DayId=%s DayReady=%d DayQueued=%d NightId=%s NightReady=%d NightQueued=%d"),
                                CurrentMeshId,
                                MaterialIndex,
                                *MID->GetName(),
                                DaytimeTextureId.IsEmpty() ? TEXT("<none>") : *DaytimeTextureId,
                                bDayReady ? 1 : 0,
                                bDayQueued ? 1 : 0,
                                NighttimeTextureId.IsEmpty() ? TEXT("<none>") : *NighttimeTextureId,
                                bNightReady ? 1 : 0,
                                bNightQueued ? 1 : 0);
                        }
                    }
                }
            }

            MaterialSetupSeconds +=
                FPlatformTime::Seconds() - MaterialSetupStartSeconds;
            ++MaterialSectionsProcessed;
        }

        if (bDynamicSnapshot)
        {
            UStaticMesh* DynamicStaticMesh = DynamicStaticMeshesById.FindRef(CurrentMeshId).Get();
            if (bBuildDynamicStaticMesh)
            {
                if (!IsValid(ProcMesh)) continue;
                FMeshDescription MeshDescription = BuildMeshDescription(ProcMesh);
                if (MeshDescription.Polygons().Num() == 0)
                {
                    int32 SectionsWithTriangles = 0;
                    int32 TotalTriangles = 0;
                    int32 TotalVertices = 0;
                    for (const TPair<int32, FOpenBVESectionBuildData>& SectionPair : Sections)
                    {
                        const FOpenBVESectionBuildData& Section = SectionPair.Value;
                        TotalVertices += Section.Vertices.Num();
                        if (Section.Triangles.Num() >= 3)
                        {
                            ++SectionsWithTriangles;
                            TotalTriangles += Section.Triangles.Num() / 3;
                        }
                    }

                    FailedDynamicStaticMeshIds.Add(CurrentMeshId);
                    UE_LOG(
                        LogTemp,
                        Warning,
                        TEXT("[OpenBVE Dynamic Instancing] Skipping mesh with no buildable geometry | Mesh=%d | MaterialSections=%d | SectionsWithTriangles=%d | Vertices=%d | Triangles=%d. This mesh ID will not be rebuilt for every snapshot."),
                        CurrentMeshId,
                        Sections.Num(),
                        SectionsWithTriangles,
                        TotalVertices,
                        TotalTriangles);
                    ProcMesh->DestroyComponent();
                    continue;
                }
                DynamicStaticMesh = NewObject<UStaticMesh>(this, NAME_None, RF_Transient);
                if (!IsValid(DynamicStaticMesh))
                {
                    ProcMesh->DestroyComponent();
                    continue;
                }
                DynamicStaticMesh->InitResources();
                DynamicStaticMesh->NeverStream = true;
                UStaticMesh::FBuildMeshDescriptionsParams BuildParams;
                BuildParams.bFastBuild = true;
                BuildParams.bAllowCpuAccess = true;
                const TArray<const FMeshDescription*> Descriptions = { &MeshDescription };
                if (!DynamicStaticMesh->BuildFromMeshDescriptions(Descriptions, BuildParams))
                {
                    FailedDynamicStaticMeshIds.Add(CurrentMeshId);
                    UE_LOG(
                        LogTemp,
                        Warning,
                        TEXT("[OpenBVE Dynamic Instancing] Runtime static-mesh build failed for mesh %d; suppressing repeated rebuild attempts for this session."),
                        CurrentMeshId);
                    ProcMesh->DestroyComponent();
                    continue;
                }

                // BuildFromMeshDescriptions may rebuild the static-mesh material
                // array from the MeshDescription. Assign the source procedural
                // materials only after the build so the runtime mesh retains
                // the actual MIDs (including their asynchronously-bound textures).
                TArray<FStaticMaterial>& StaticMaterials = DynamicStaticMesh->GetStaticMaterials();
                StaticMaterials.Reset();
                const int32 SourceMaterialCount = ProcMesh->GetNumMaterials();
                for (int32 MaterialIndex = 0; MaterialIndex < SourceMaterialCount; ++MaterialIndex)
                {
                    const FName SlotName(*FString::Printf(TEXT("Material_%d"), MaterialIndex));
                    UMaterialInterface* SourceMaterial = ProcMesh->GetMaterial(MaterialIndex);
                    FStaticMaterial& StaticMaterial = StaticMaterials.AddDefaulted_GetRef();
                    StaticMaterial.MaterialInterface = SourceMaterial;
                    StaticMaterial.MaterialSlotName = SlotName;
                    StaticMaterial.ImportedMaterialSlotName = SlotName;

                    // Runtime-built meshes do not get the UV density metadata
                    // that the editor normally calculates for imported meshes.
                    // Mark channel 0 initialized (OpenBVE geometry always exports
                    // its texture coordinates in UV0) so the renderer and texture
                    // streaming system do not treat this slot as uninitialized.
                    StaticMaterial.UVChannelData.bInitialized = true;
                    StaticMaterial.UVChannelData.LocalUVDensities[0] = 1.0f;

                    UE_LOG(
                        LogTemp,
                        Display,
                        TEXT("[OpenBVE Dynamic Instancing] Material slot | Mesh=%d | Slot=%d | Name=%s | Material=%s | Class=%s | MID=%d"),
                        CurrentMeshId,
                        MaterialIndex,
                        *SlotName.ToString(),
                        IsValid(SourceMaterial) ? *SourceMaterial->GetName() : TEXT("<null>"),
                        IsValid(SourceMaterial) ? *SourceMaterial->GetClass()->GetName() : TEXT("<null>"),
                        Cast<UMaterialInstanceDynamic>(SourceMaterial) ? 1 : 0);
                }

                if (StaticMaterials.Num() == 0)
                {
                    UE_LOG(
                        LogTemp,
                        Warning,
                        TEXT("[OpenBVE Dynamic Instancing] Runtime mesh %d has no material slots after build."),
                        CurrentMeshId);
                }

                DynamicStaticMeshesById.Add(CurrentMeshId, DynamicStaticMesh);
                ProcMesh->DestroyComponent();
                ProcMesh = nullptr;
                UE_LOG(LogTemp, Display, TEXT("[OpenBVE Dynamic Instancing] Built shared static mesh %d | Sections=%d | Materials=%d"),
                    CurrentMeshId, Sections.Num(), StaticMaterials.Num());
            }
            if (!IsValid(DynamicStaticMesh)) continue;

            double CarIndexNumber = -1.0;
            Instance->TryGetNumberField(TEXT("carIndex"), CarIndexNumber);
            // Dynamic scenery (road vehicles, etc.) is not necessarily attached
            // to another train car. Use INDEX_NONE for world-attached instances;
            // TFOs retain their per-car grouping.
            FDynamicInstanceGroupKey GroupKey;
            GroupKey.MeshId = CurrentMeshId;
            GroupKey.CarIndex = CarIndexNumber >= 0.0
                ? static_cast<int32>(CarIndexNumber)
                : INDEX_NONE;
            UInstancedStaticMeshComponent* GroupComponent = DynamicInstanceGroups.FindRef(GroupKey).Get();
            if (!IsValid(GroupComponent))
            {
                GroupComponent = NewObject<UInstancedStaticMeshComponent>(this, NAME_None, RF_Transient);
                if (!IsValid(GroupComponent)) continue;
                GroupComponent->SetMobility(EComponentMobility::Movable);
                GroupComponent->SetCollisionEnabled(ECollisionEnabled::NoCollision);
                GroupComponent->SetStaticMesh(DynamicStaticMesh);
                GroupComponent->SetupAttachment(RootComponent);
                GroupComponent->RegisterComponent();
                DynamicInstanceGroups.Add(GroupKey, GroupComponent);

                UE_LOG(
                    LogTemp,
                    Display,
                    TEXT("[OpenBVE Dynamic Instancing] Created ISMC group | Mesh=%d | CarIndex=%d | Component=%s | StaticMesh=%s | MaterialSlots=%d"),
                    CurrentMeshId,
                    GroupKey.CarIndex,
                    *GroupComponent->GetName(),
                    *DynamicStaticMesh->GetName(),
                    DynamicStaticMesh->GetStaticMaterials().Num());

                for (int32 SlotIndex = 0;
                    SlotIndex < DynamicStaticMesh->GetStaticMaterials().Num();
                    ++SlotIndex)
                {
                    UMaterialInterface* GroupMaterial =
                        GroupComponent->GetMaterial(SlotIndex);
                    UE_LOG(
                        LogTemp,
                        Display,
                        TEXT("[OpenBVE Dynamic Instancing] ISMC material | Mesh=%d | CarIndex=%d | Slot=%d | Material=%s | Class=%s"),
                        CurrentMeshId,
                        GroupKey.CarIndex,
                        SlotIndex,
                        IsValid(GroupMaterial) ? *GroupMaterial->GetName() : TEXT("<null>"),
                        IsValid(GroupMaterial) ? *GroupMaterial->GetClass()->GetName() : TEXT("<null>"));
                }
            }
            const int32 NewIndex = GroupComponent->AddInstance(FTransform::Identity, false);
            DynamicInstanceLocations.Add(InstanceId, FDynamicInstanceLocation{ GroupKey, NewIndex });
            DynamicInstanceMeshIds.Add(InstanceId, CurrentMeshId);
            ++DebugCreatedComponent;
            ++ImportedInstanceCount;
            continue;
        }
        TArray<double> ModelMatrixValues;

        if (ReadNumberArray(
            Instance,
            TEXT("modelMatrix"),
            ModelMatrixValues) &&
            ModelMatrixValues.Num() >= 16)
        {
            UE_LOG(
                LogTemp,
                Verbose,
                TEXT("[OpenBVE Orientation Debug] Instance=%d Mesh=%d | "
                    "Row0: %.3f %.3f %.3f %.3f | "
                    "Row1: %.3f %.3f %.3f %.3f | "
                    "Row2: %.3f %.3f %.3f %.3f | "
                    "Row3: %.3f %.3f %.3f %.3f"),
                static_cast<int32>(InstanceIdNumber),
                static_cast<int32>(MeshIdNumber),
                ModelMatrixValues[0],
                ModelMatrixValues[1],
                ModelMatrixValues[2],
                ModelMatrixValues[3],
                ModelMatrixValues[4],
                ModelMatrixValues[5],
                ModelMatrixValues[6],
                ModelMatrixValues[7],
                ModelMatrixValues[8],
                ModelMatrixValues[9],
                ModelMatrixValues[10],
                ModelMatrixValues[11],
                ModelMatrixValues[12],
                ModelMatrixValues[13],
                ModelMatrixValues[14],
                ModelMatrixValues[15]
            );

            UE_LOG(
                LogTemp,
                Verbose,
                TEXT("[OpenBVE Position Debug] Instance=%d Mesh=%d | "
                    "WorldPosition=(%.3f, %.3f, %.3f) | "
                    "MatrixTranslation=(%.3f, %.3f, %.3f)"),
                static_cast<int32>(InstanceIdNumber),
                static_cast<int32>(MeshIdNumber),
                PositionValues[0],
                PositionValues[1],
                PositionValues[2],
                ModelMatrixValues[12],
                ModelMatrixValues[13],
                ModelMatrixValues[14]
            );
        }
        // Use the complete modelMatrix translation for scenery.
// Animated state offsets are included in this translation.
// Preserve the existing train-object convention.
        FVector OpenBVEPosition;

        if (ModelMatrixValues.Num() >= 16)
        {
            OpenBVEPosition = FVector(
                ModelMatrixValues[12],
                ModelMatrixValues[13],
                -ModelMatrixValues[14]);
        }
        else
        {
            OpenBVEPosition = FVector(
                PositionValues[0],
                PositionValues[1],
                PositionValues[2]);
        }
        

        // Interior geometry uses train-local coordinates. Attach it to the train
        // before applying the corresponding world position so it follows the
        // train continuously between IPC snapshots.
        const bool bAttachInteriorToTrain =
            bTrainSnapshot && bIsInterior && IsValid(TrainActor) &&
            IsValid(TrainActor->GetRootComponent());
        if (bAttachInteriorToTrain)
        {
            ProcMesh->AttachToComponent(
                TrainActor->GetRootComponent(),
                FAttachmentTransformRules::KeepWorldTransform);
            // The exported modelMatrix translation is already in
            // OpenBVE world coordinates. Do not transform it by the train
            // actor again; attachment preserves this world position and lets
            // the train carry the cab from its correct relative offset.
            ProcMesh->SetWorldLocation(
                ConvertOpenBVEPosition(OpenBVEPosition));
        }
        else
        {
            ProcMesh->SetWorldLocation(
                GetActorTransform().TransformPosition(
                    ConvertOpenBVEPosition(OpenBVEPosition)));
        }

        // Read the OpenBVE model matrix.
        //TArray<double> ModelMatrixValues;

        if (ReadNumberArray(
            Instance,
            TEXT("modelMatrix"),
            ModelMatrixValues) &&
            ModelMatrixValues.Num() >= 16)
        {
            FMatrix SourceMatrix = FMatrix::Identity;

            for (int32 Row = 0; Row < 4; ++Row)
            {
                for (int32 Column = 0; Column < 4; ++Column)
                {
                    SourceMatrix.M[Row][Column] =
                        ModelMatrixValues[Row * 4 + Column];
                }
            }

            // We already place the object using worldPosition.
            // Remove matrix translation to avoid applying it twice.
            SourceMatrix.M[3][0] = 0.0;
            SourceMatrix.M[3][1] = 0.0;
            SourceMatrix.M[3][2] = 0.0;

            // OpenBVE (X,Y,Z) -> Unreal (Z,-X,Y).
            const FMatrix AxisConversion(
                FPlane(0, -1, 0, 0),
                FPlane(0, 0, 1, 0),
                FPlane(1, 0, 0, 0),
                FPlane(0, 0, 0, 1));

            // Convert the matrix basis into Unreal coordinates.
            const FMatrix ConvertedMatrix =
                AxisConversion.GetTransposed() *
                SourceMatrix *
                AxisConversion;

            if (bTrainSnapshot && bIsInterior)
            {
                FMatrix ReversedInteriorMatrix;
                bool bRotatesAroundOpenBveX = false;
                FVector ConvertedAnimationAxis = FVector::ZeroVector;
                float AnimationAngleDegrees = 0.0f;
                FMatrix ConvertedAnimatedMatrix = FMatrix::Identity;
                FMatrix ConvertedFixedMatrix = FMatrix::Identity;
                FString InteriorRotationFailureReason;
                const bool bHasAnimatedRotation =
                    TryAnalyzeInteriorAnimatedRotation(
                        Instance,
                        SourceMatrix,
                        AxisConversion,
                        ReversedInteriorMatrix,
                        bRotatesAroundOpenBveX,
                        ConvertedAnimationAxis,
                        AnimationAngleDegrees,
                        ConvertedAnimatedMatrix,
                        ConvertedFixedMatrix,
                        InteriorRotationFailureReason);

                // ModelMatrix already contains OpenBVE's evaluated cab
                // orientation, so use the converted matrix without a second
                // animation reversal or an extra 180-degree basis correction.
                const FMatrix InteriorRotationMatrix =
                    bHasAnimatedRotation
                    ? ReversedInteriorMatrix
                    : ConvertedMatrix;

                UE_LOG(
                    LogTemp,
                    Verbose,
                    TEXT("[OpenBVE Interior Axis Target] Path=Create Instance=%d Mesh=%d TrainSnapshot=%d Interior=%d AnimatedMetadata=%d AdditionalCorrection=0 Failure=%s"),
                    static_cast<int32>(InstanceIdNumber),
                    static_cast<int32>(MeshIdNumber),
                    bTrainSnapshot ? 1 : 0,
                    bIsInterior ? 1 : 0,
                    bHasAnimatedRotation ? 1 : 0,
                    InteriorRotationFailureReason.IsEmpty() ? TEXT("none") : *InteriorRotationFailureReason);

                FQuat ObjectRotation =
                    FTransform(InteriorRotationMatrix).GetRotation();

                ProcMesh->SetWorldRotation(
                    GetActorQuat() * ObjectRotation);

                const FRotator DebugRotator = ObjectRotation.Rotator();
                UE_LOG(
                    LogTemp,
                    Display,
                    TEXT("[OpenBVE Interior Rotation] Instance=%d | AnimatedMetadata=%s | BasisCorrection=none | Rotator=(P=%.2f,Y=%.2f,R=%.2f)"),
                    static_cast<int32>(InstanceIdNumber),
                    bHasAnimatedRotation ? TEXT("read") : TEXT("missing"),
                    DebugRotator.Pitch,
                    DebugRotator.Yaw,
                    DebugRotator.Roll);

                if (bHasAnimatedRotation)
                {
                    const FVector FixedX(
                        ConvertedFixedMatrix.M[0][0],
                        ConvertedFixedMatrix.M[0][1],
                        ConvertedFixedMatrix.M[0][2]);
                    const FVector FixedY(
                        ConvertedFixedMatrix.M[1][0],
                        ConvertedFixedMatrix.M[1][1],
                        ConvertedFixedMatrix.M[1][2]);
                    const FVector FixedZ(
                        ConvertedFixedMatrix.M[2][0],
                        ConvertedFixedMatrix.M[2][1],
                        ConvertedFixedMatrix.M[2][2]);
                    const FVector FinalX(
                        InteriorRotationMatrix.M[0][0],
                        InteriorRotationMatrix.M[0][1],
                        InteriorRotationMatrix.M[0][2]);
                    const FVector FinalY(
                        InteriorRotationMatrix.M[1][0],
                        InteriorRotationMatrix.M[1][1],
                        InteriorRotationMatrix.M[1][2]);
                    const FVector FinalZ(
                        InteriorRotationMatrix.M[2][0],
                        InteriorRotationMatrix.M[2][1],
                        InteriorRotationMatrix.M[2][2]);
                    UE_LOG(
                        LogTemp,
                        Warning,
                        TEXT("[OpenBVE Needle Transform Debug] Instance=%d Mesh=%d Axis=%s AngleDeg=%.3f XAxisAnimation=%d XAnimBasis=(%s)|(%s)|(%s) ModelBasis=(%s)|(%s)|(%s) FinalBasis=(%s)|(%s)|(%s)"),
                        static_cast<int32>(InstanceIdNumber),
                        static_cast<int32>(MeshIdNumber),
                        *ConvertedAnimationAxis.ToString(),
                        AnimationAngleDegrees,
                        bRotatesAroundOpenBveX ? 1 : 0,
                        *FVector(ConvertedAnimatedMatrix.M[0][0], ConvertedAnimatedMatrix.M[0][1], ConvertedAnimatedMatrix.M[0][2]).ToString(),
                        *FVector(ConvertedAnimatedMatrix.M[1][0], ConvertedAnimatedMatrix.M[1][1], ConvertedAnimatedMatrix.M[1][2]).ToString(),
                        *FVector(ConvertedAnimatedMatrix.M[2][0], ConvertedAnimatedMatrix.M[2][1], ConvertedAnimatedMatrix.M[2][2]).ToString(),
                        *FixedX.ToString(),
                        *FixedY.ToString(),
                        *FixedZ.ToString(),
                        *FinalX.ToString(),
                        *FinalY.ToString(),
                        *FinalZ.ToString());
                }
            }
            else
            {
                // Keep the established conversion for scenery and exterior
                // train objects unchanged.
                FRotator ObjectRotator =
                    FTransform(ConvertedMatrix).Rotator();
                ObjectRotator.Pitch *= -1.0;

                ProcMesh->SetWorldRotation(
                    GetActorQuat() * ObjectRotator.Quaternion());
            }
        }
        else
        {
            UE_LOG(
                LogTemp,
                Warning,
                TEXT("[OpenBVE Orientation] Missing or invalid modelMatrix."));

            ProcMesh->SetWorldRotation(GetActorRotation());
        }

        TargetComponents.Add(ProcMesh);

        if (bTrainSnapshot && bIsInterior)
        {
            ImportedTrainInteriorComponents.Add(ProcMesh);
            ++NewlyCreatedInteriorComponents;
        }

        TargetComponentsByInstanceId.Add(
            static_cast<int32>(InstanceIdNumber),
            ProcMesh);
        if (bDynamicSnapshot || bTrainSnapshot)
        {
            (bTrainSnapshot ? TrainInstanceMeshIds : DynamicInstanceMeshIds).Add(
                static_cast<int32>(InstanceIdNumber),
                CurrentMeshId);
        }

        ++DebugCreatedComponent;
        ++ImportedInstanceCount;
    }

    // Cab parts placed by this snapshot; unchanged static parts keep their offset.
    TArray<UProceduralMeshComponent*> PlacedCabParts;
    // Every train part placed by this snapshot, exterior included.
    TArray<UProceduralMeshComponent*> PlacedTrainParts;
    TMap<UProceduralMeshComponent*, int32> PartCar;

    // Where each other train's car was when this snapshot was built.
    TMap<int32, FTransform> OtherCarsAtSnapshot;
    const TArray<TSharedPtr<FJsonValue>>* OtherData = nullptr;
    if (bDynamicSnapshot && Snapshot->TryGetArrayField(TEXT("carTransforms"), OtherData))
    {
        for (int32 First = 0; First + 9 < OtherData->Num(); First += 10)
        {
            OtherCarsAtSnapshot.Add(static_cast<int32>((*OtherData)[First]->AsNumber()),
                OtherCarTransform(*OtherData, First));
        }
    }

    // Place every train part with OpenBVE's full ModelMatrix (scale, animation,
    // the part's own offset, car orientation and position), as its renderer does.
    if (bTrainSnapshot || bDynamicSnapshot)
    {
        const double Side = bInvertOpenBVEHorizontalAxis ? -1.0 : 1.0;
        // Row vectors: OpenBVE (X,Y,Z) -> Unreal (Z, Side*X, Y).
        const FMatrix Axes(
            FPlane(0, Side, 0, 0),
            FPlane(0, 0, 1, 0),
            FPlane(1, 0, 0, 0),
            FPlane(0, 0, 0, 1));
        // OpenBVE's shader and matrices negate Z.
        const FMatrix FlipZ = FScaleMatrix(FVector(1.0, 1.0, -1.0));

        for (const TSharedPtr<FJsonValue>& Value : *InstanceArray)
        {
            const TSharedPtr<FJsonObject>* Item = nullptr;
            const TArray<TSharedPtr<FJsonValue>>* M = nullptr;
            double Id = INDEX_NONE;
            if (!Value.IsValid() || !Value->TryGetObject(Item) ||
                !(*Item)->TryGetNumberField(TEXT("instanceId"), Id) ||
                !(*Item)->TryGetArrayField(TEXT("modelMatrix"), M) || M->Num() < 16)
            {
                continue;
            }
            if (bDynamicSnapshot)
            {
                FDynamicInstanceLocation* Location = DynamicInstanceLocations.Find(static_cast<int32>(Id));
                if (!Location) continue;
                UInstancedStaticMeshComponent* GroupComponent = DynamicInstanceGroups.FindRef(Location->Group).Get();
                if (!IsValid(GroupComponent) || Location->InstanceIndex < 0 || Location->InstanceIndex >= GroupComponent->GetInstanceCount()) continue;
                FMatrix DynamicSource = FMatrix::Identity;
                for (int32 Row = 0; Row < 3; ++Row)
                    for (int32 Column = 0; Column < 3; ++Column)
                        DynamicSource.M[Row][Column] = (*M)[Row * 4 + Column]->AsNumber();
                FMatrix DynamicWorld = Axes.GetTransposed() * FlipZ * DynamicSource * FlipZ * Axes;
                DynamicWorld.SetOrigin(ConvertOpenBVEPosition(FVector((*M)[12]->AsNumber(), (*M)[13]->AsNumber(), -(*M)[14]->AsNumber())));
                double CarKey = -1.0;
                (*Item)->TryGetNumberField(TEXT("carIndex"), CarKey);
                const int32 CarIndex = static_cast<int32>(CarKey);
                const FTransform* CarAtSnapshot =
                    CarKey >= 0.0 ? OtherCarsAtSnapshot.Find(CarIndex) : nullptr;

                if (CarAtSnapshot)
                {
                    // Train-following objects stay car-relative so the anchor's
                    // interpolated motion carries the entire instanced group.
                    USceneComponent* Anchor = OtherCarAnchors.FindRef(CarIndex).Get();
                    if (!IsValid(Anchor))
                    {
                        Anchor = NewObject<USceneComponent>(this);
                        Anchor->SetMobility(EComponentMobility::Movable);
                        Anchor->RegisterComponent();
                        Anchor->SetWorldTransform(*CarAtSnapshot);
                        OtherCarAnchors.Add(CarIndex, Anchor);
                    }
                    if (GroupComponent->GetAttachParent() != Anchor)
                    {
                        GroupComponent->AttachToComponent(Anchor, FAttachmentTransformRules::KeepWorldTransform);
                        GroupComponent->SetRelativeTransform(FTransform::Identity);
                    }

                    const FTransform Relative =
                        FTransform(DynamicWorld).GetRelativeTransform(*CarAtSnapshot);
                    GroupComponent->UpdateInstanceTransform(
                        Location->InstanceIndex, Relative, false, true, true);
                }
                else
                {
                    // Ordinary animated scenery has no car anchor. Keep its
                    // component under the importer root and apply its world
                    // transform relative to that component.
                    if (GroupComponent->GetAttachParent() != RootComponent)
                    {
                        GroupComponent->AttachToComponent(
                            RootComponent, FAttachmentTransformRules::KeepWorldTransform);
                    }

                    const FTransform Relative =
                        FTransform(DynamicWorld).GetRelativeTransform(
                            GroupComponent->GetComponentTransform());
                    GroupComponent->UpdateInstanceTransform(
                        Location->InstanceIndex, Relative, false, true, true);
                }
                continue;
            }

            TObjectPtr<UProceduralMeshComponent>* Found =
                TargetComponentsByInstanceId.Find(static_cast<int32>(Id));
            if (!Found || !IsValid(Found->Get()))
            {
                continue;
            }

            FMatrix Source = FMatrix::Identity;
            for (int32 Row = 0; Row < 3; ++Row)
            {
                for (int32 Column = 0; Column < 3; ++Column)
                {
                    Source.M[Row][Column] = (*M)[Row * 4 + Column]->AsNumber();
                }
            }
            FMatrix World = Axes.GetTransposed() * FlipZ * Source * FlipZ * Axes;
            World.SetOrigin(ConvertOpenBVEPosition(FVector(
                (*M)[12]->AsNumber(), (*M)[13]->AsNumber(), -(*M)[14]->AsNumber())));
            if (bDynamicSnapshot)
            {
                // Only other trains' parts; scenery keeps its existing placement.
                double CarKey = -1.0;
                (*Item)->TryGetNumberField(TEXT("carIndex"), CarKey);
                const int32 Key = static_cast<int32>(CarKey);
                const FTransform* CarThen = CarKey >= 0.0 ? OtherCarsAtSnapshot.Find(Key) : nullptr;
                if (!CarThen)
                {
                    continue;
                }
                USceneComponent* Anchor = OtherCarAnchors.FindRef(Key).Get();
                if (!IsValid(Anchor))
                {
                    Anchor = NewObject<USceneComponent>(this);
                    Anchor->SetMobility(EComponentMobility::Movable);
                    Anchor->RegisterComponent();
                    Anchor->SetWorldTransform(*CarThen);
                    OtherCarAnchors.Add(Key, Anchor);
                }
                const FTransform Relative = FTransform(World).GetRelativeTransform(*CarThen);
                if ((*Found)->GetAttachParent() != Anchor)
                {
                    (*Found)->AttachToComponent(Anchor, FAttachmentTransformRules::KeepWorldTransform);
                }
                (*Found)->SetRelativeTransform(Relative);
                continue;
            }
            (*Found)->SetWorldTransform(FTransform(World));
            PlacedTrainParts.Add(Found->Get());
            double CarIndex = -1.0;
            if ((*Item)->TryGetNumberField(TEXT("carIndex"), CarIndex) && CarIndex >= 0.0)
            {
                PartCar.Add(Found->Get(), static_cast<int32>(CarIndex));
            }
            if (ImportedTrainInteriorComponents.Contains(Found->Get()))
            {
                PlacedCabParts.Add(Found->Get());
            }

            // Apply cab/exterior visibility now, so rebuilt parts do not flash.
            bool bInteriorPart = false;
            (*Item)->TryGetBoolField(TEXT("isInterior"), bInteriorPart);
            if (IsValid(IpcActor) && IpcActor->CameraState.bInteriorModeValid)
            {
                (*Found)->SetVisibility(IpcActor->CameraState.bIsInterior == bInteriorPart, true);
            }
        }
    }

    // OpenBVE builds this kind of cab from the camera, so hold it rigidly to the
    // camera between snapshots. Without this it lags, then jumps back.
    const TArray<TSharedPtr<FJsonValue>>* CameraRef = nullptr;
    if (bTrainSnapshot && IsValid(InteriorCameraActor) &&
        IsValid(InteriorCameraActor->GetRootComponent()) &&
        Snapshot->TryGetArrayField(TEXT("referenceCamera"), CameraRef) && CameraRef->Num() == 9)
    {
        auto ReadVector = [CameraRef](int32 First)
        {
            return FVector((*CameraRef)[First]->AsNumber(), (*CameraRef)[First + 1]->AsNumber(), (*CameraRef)[First + 2]->AsNumber());
        };
        const FTransform CameraAtSnapshot(
            MakeSafeOpenBVERotation(
                ConvertOpenBVENormal(ReadVector(3)),
                ConvertOpenBVENormal(ReadVector(6))),
            ConvertOpenBVEPosition(ReadVector(0)));

        USceneComponent* CameraRoot = InteriorCameraActor->GetRootComponent();
        for (UProceduralMeshComponent* Component : PlacedCabParts)
        {
            if (!IsValid(Component))
            {
                continue;
            }
            const FTransform Relative =
                Component->GetComponentTransform().GetRelativeTransform(CameraAtSnapshot);
            Component->AttachToComponent(CameraRoot, FAttachmentTransformRules::KeepWorldTransform);
            Component->SetRelativeTransform(Relative);
        }
    }

    // Cab poses in the snapshot are world poses at the moment OpenBVE built it.
    // The train has moved since, so convert them to offsets from the train
    // as it was at that same moment.
    const TArray<TSharedPtr<FJsonValue>>* Ref = nullptr;
    if (bTrainSnapshot && IsValid(TrainActor) && IsValid(TrainActor->GetRootComponent()) &&
        Snapshot->TryGetArrayField(TEXT("referenceTransform"), Ref) && Ref->Num() == 9)
    {
        auto ReadVector = [Ref](int32 First)
        {
            return FVector((*Ref)[First]->AsNumber(), (*Ref)[First + 1]->AsNumber(), (*Ref)[First + 2]->AsNumber());
        };
        const FTransform TrainAtSnapshot(
            MakeSafeOpenBVERotation(
                ConvertOpenBVENormal(ReadVector(3)),
                ConvertOpenBVENormal(ReadVector(6))),
            ConvertOpenBVEPosition(ReadVector(0)));

        // Attach exterior parts too, so they move with the train on every state
        // update instead of only when the next train snapshot arrives.
        USceneComponent* TrainRoot = TrainActor->GetRootComponent();

        // Where each car was when the snapshot was built.
        TMap<int32, FTransform> CarsAtSnapshot;
        const TArray<TSharedPtr<FJsonValue>>* CarData = nullptr;
        if (Snapshot->TryGetArrayField(TEXT("carTransforms"), CarData))
        {
            auto Read = [CarData](int32 First)
            {
                return FVector((*CarData)[First]->AsNumber(), (*CarData)[First + 1]->AsNumber(), (*CarData)[First + 2]->AsNumber());
            };
            for (int32 First = 0; First + 9 < CarData->Num(); First += 10)
            {
                const int32 Index = static_cast<int32>((*CarData)[First]->AsNumber());
                const FTransform AtSnapshot(
                    MakeSafeOpenBVERotation(
                        ConvertOpenBVENormal(Read(First + 4)),
                        ConvertOpenBVENormal(Read(First + 7))),
                    ConvertOpenBVEPosition(Read(First + 1)));
                CarsAtSnapshot.Add(Index, AtSnapshot);

                if (!IsValid(CarAnchors.FindRef(Index)))
                {
                    USceneComponent* Anchor = NewObject<USceneComponent>(this);
                    Anchor->SetMobility(EComponentMobility::Movable);
                    Anchor->RegisterComponent();
                    Anchor->SetWorldTransform(AtSnapshot);
                    CarAnchors.Add(Index, Anchor);
                }
            }
        }
        for (UProceduralMeshComponent* Component : PlacedTrainParts)
        {
            const bool bHeldByCamera = IsValid(Component) && IsValid(InteriorCameraActor) &&
                Component->GetAttachParent() == InteriorCameraActor->GetRootComponent();
            if (IsValid(Component) && !bHeldByCamera)
            {
                // Offset from this part's own car; fall back to the train as a whole.
                const int32 Car = PartCar.Contains(Component) ? PartCar[Component] : INDEX_NONE;
                const FTransform* CarAtSnapshot = CarsAtSnapshot.Find(Car);
                USceneComponent* Parent = CarAtSnapshot ? CarAnchors.FindRef(Car).Get() : TrainRoot;
                const FTransform Relative = Component->GetComponentTransform().GetRelativeTransform(
                    CarAtSnapshot ? *CarAtSnapshot : TrainAtSnapshot);
                if (Component->GetAttachParent() != Parent)
                {
                    Component->AttachToComponent(Parent, FAttachmentTransformRules::KeepWorldTransform);
                }
                Component->SetRelativeTransform(Relative);
            }
        }
    }

    // Unchanged parts are left out of instances; they are still alive if listed here.
    const TArray<TSharedPtr<FJsonValue>>* ActiveIds = nullptr;
    if (Snapshot->TryGetArrayField(TEXT("activeInstanceIds"), ActiveIds))
    {
        for (const TSharedPtr<FJsonValue>& ActiveId : *ActiveIds)
        {
            SnapshotInstanceIds.Add(static_cast<int32>(ActiveId->AsNumber()));
        }
    }

    // TextureShiftX/YFunction: add the change in offset to the component's UVs.
    for (const TSharedPtr<FJsonValue>& Value : *InstanceArray)
    {
        const TSharedPtr<FJsonObject>* Item = nullptr;
        double Id = INDEX_NONE;
        if (!Value.IsValid() || !Value->TryGetObject(Item) ||
            !(*Item)->TryGetNumberField(TEXT("instanceId"), Id))
        {
            continue;
        }
        if (bDynamicSnapshot) continue; // Animated objects do not use texture-offset UV mutation.
        TObjectPtr<UProceduralMeshComponent>* Found =
            TargetComponentsByInstanceId.Find(static_cast<int32>(Id));
        if (!Found || !IsValid(Found->Get()))
        {
            continue;
        }
        UProceduralMeshComponent* Component = Found->Get();

        FVector2D Offset(0.0, 0.0);
        const TArray<TSharedPtr<FJsonValue>>* Shift = nullptr;
        if ((*Item)->TryGetArrayField(TEXT("textureOffset"), Shift) && Shift->Num() == 2)
        {
            Offset = FVector2D((*Shift)[0]->AsNumber(), (*Shift)[1]->AsNumber());
        }
        const FVector2D Delta = Offset - AppliedTextureShift.FindRef(Component);
        if (Delta.IsNearlyZero(1.e-6))
        {
            continue;
        }

        for (int32 SectionIndex = 0; SectionIndex < Component->GetNumSections(); ++SectionIndex)
        {
            const FProcMeshSection* Section = Component->GetProcMeshSection(SectionIndex);
            if (!Section || Section->ProcVertexBuffer.Num() == 0)
            {
                continue;
            }
            TArray<FVector> Positions;
            TArray<FVector2D> ShiftedUVs;
            for (const FProcMeshVertex& Vertex : Section->ProcVertexBuffer)
            {
                Positions.Add(Vertex.Position);
                ShiftedUVs.Add(Vertex.UV0 + Delta);
            }
            Component->UpdateMeshSection(SectionIndex, Positions, TArray<FVector>(), ShiftedUVs,
                TArray<FColor>(), TArray<FProcMeshTangent>());
        }
        AppliedTextureShift.Add(Component, Offset);
    }

    TArray<int32> RemovedInstanceIds;
    if (bDynamicSnapshot)
    {
        for (const TPair<int32, FDynamicInstanceLocation>& Pair : DynamicInstanceLocations)
            if (!SnapshotInstanceIds.Contains(Pair.Key)) RemovedInstanceIds.Add(Pair.Key);
    }
    else if (bTrainSnapshot)
    {
        UE_LOG(
            LogTemp,
            Verbose,
            TEXT("[OpenBVE Interior JSON] Fields present: %d | "
                "Boolean reads successful: %d | True values: %d"),
            InteriorFieldPresentCount,
            InteriorBoolReadCount,
            InteriorTrueCount);
    }
    UE_LOG(
        LogTemp,
        Verbose,
        TEXT("[OpenBVE DayNight Range] %s | Instances=%d | Min=%.1f | Max=%.1f"),
        bTrainSnapshot ? TEXT("TRAIN") : (bDynamicSnapshot ? TEXT("DYNAMIC") : TEXT("SCENERY")),
        DayNightBlendInstanceCount,
        MinDayNightBlend,
        MaxDayNightBlend
    );
    for (const TPair<int32, TObjectPtr<UProceduralMeshComponent>>& Pair
        : TargetComponentsByInstanceId)
    {
        if ((bCabSnapshot && Pair.Key >= 2000000 && !SnapshotInstanceIds.Contains(Pair.Key)) || (!bCabSnapshot && bTrainSnapshot && Pair.Key < 2000000 && !SnapshotInstanceIds.Contains(Pair.Key)) || (!bTrainSnapshot && !bCabSnapshot && !SnapshotInstanceIds.Contains(Pair.Key)))
        {
            RemovedInstanceIds.Add(Pair.Key);
        }
    }

    for (int32 InstanceId : RemovedInstanceIds)
    {
        if (bDynamicSnapshot)
        {
            RemoveDynamicInstance(InstanceId);
            DynamicInstanceMeshIds.Remove(InstanceId);
            continue;
        }
        TObjectPtr<UProceduralMeshComponent>* Component =
            TargetComponentsByInstanceId.Find(InstanceId);

        if (Component && IsValid(Component->Get()))
        {
            UE_LOG(LogTemp, Warning,
                TEXT("[OpenBVE Component Lifecycle] Removing stale instance | Snapshot=%s | Revision=%d | Instance=%d | Component=%s | Registered=%d"),
                bTrainSnapshot ? TEXT("TRAIN") : (bDynamicSnapshot ? TEXT("DYNAMIC") : TEXT("SCENERY")),
                SnapshotRevision,
                InstanceId,
                *Component->Get()->GetName(),
                Component->Get()->IsRegistered() ? 1 : 0);
            Component->Get()->DestroyComponent();
            if (bTrainSnapshot)
            {
                ImportedTrainInteriorComponents.Remove(Component->Get());
            }
            if (bDynamicSnapshot)
            {
                DynamicInstanceMeshIds.Remove(InstanceId);
                TargetComponents.Remove(Component->Get());
            }
        }

        if (bTrainSnapshot)
        {
            TrainInstanceMeshIds.Remove(InstanceId);
        }

        TargetComponentsByInstanceId.Remove(InstanceId);
    }

    ImportedInstanceCount = bDynamicSnapshot ? DynamicInstanceLocations.Num() : TargetComponentsByInstanceId.Num();
    if (bTrainSnapshot)
    {
        UE_LOG(
            LogTemp,
            Warning,
            TEXT(
                "[OpenBVE Interior Debug] "
                "Snapshot interior instances: %d | "
                "Already existing: %d | "
                "Newly registered: %d | "
                "Interior components currently registered: %d"
            ),
            InteriorInstancesInSnapshot,
            ExistingInteriorInstances,
            NewlyCreatedInteriorComponents,
            ImportedTrainInteriorComponents.Num()
        );
    }

    ImportedMeshCount = MeshesById.Num();
    bHasImportedSnapshot = true;

    if (bCabSnapshot)
    {
        LastProcessedCabSnapshotRevision = SnapshotRevision;
    }
    else if (bTrainSnapshot)
    {
        LastProcessedTrainSnapshotRevision = SnapshotRevision;
    }
    else if (bDynamicSnapshot)
    {
        LastProcessedDynamicSnapshotRevision = SnapshotRevision;
    }
    else
    {
        LastProcessedSnapshotRevision = SnapshotRevision;
    }

    if (bTrainSnapshot)
    {
        UE_LOG(
            LogTemp,
            Warning,
            TEXT("[OpenBVE Train Import Trace] Instances=%d | MeshDefinitions=%d | MissingMesh=%d | MissingPosition=%d | Existing=%d | Created=%d | TrainComponents=%d"),
            InstanceArray ? InstanceArray->Num() : -1,
            MeshesById.Num(),
            DebugMissingMesh,
            DebugMissingPosition,
            DebugExistingComponent,
            DebugCreatedComponent,
            ImportedTrainComponents.Num()
        );
    }
    else if (!bDynamicSnapshot)
    {
        UE_LOG(
            LogTemp,
            Warning,
            TEXT("[OpenBVE Scenery Import Trace] Revision=%d | SnapshotInstances=%d | ActiveIds=%d | MeshDefinitionsInSnapshot=%d | CachedMeshes=%d | MissingMesh=%d | MissingPosition=%d | Existing=%d | Created=%d | TotalComponents=%d"),
            SnapshotRevision,
            InstanceArray ? InstanceArray->Num() : -1,
            SnapshotInstanceIds.Num(),
            MeshArray ? MeshArray->Num() : -1,
            MeshesById.Num(),
            DebugMissingMesh,
            DebugMissingPosition,
            DebugExistingComponent,
            DebugCreatedComponent,
            ImportedComponentsByInstanceId.Num());
    }

    UE_LOG(LogTemp, Display,
        TEXT("[OpenBVE Objects] Imported %d instances from %d mesh definitions."),
        ImportedInstanceCount,
        ImportedMeshCount);

    const double SnapshotBuildMs =
        (FPlatformTime::Seconds() - SnapshotBuildStartSeconds) * 1000.0;

    UE_LOG(
        LogTemp,
        Display,
        TEXT("[OpenBVE PERF] %s | Geometry/materials/components: %.1f ms | Instances: %d | Meshes: %d"),
        bTrainSnapshot ? TEXT("TRAIN") : TEXT("SCENERY"),
        SnapshotBuildMs,
        ImportedInstanceCount,
        ImportedMeshCount);

    UE_LOG(
        LogTemp,
        Display,
        TEXT("[OpenBVE PERF] %s BUILD STAGES | Geometry conversion: %.2f ms | Component create/register: %.2f ms (%d) | Mesh sections: %.2f ms (%d) | Material processing: %.2f ms (%d sections)"),
        bTrainSnapshot ? TEXT("TRAIN") : TEXT("SCENERY"),
        MeshGeometryConversionSeconds * 1000.0,
        ComponentCreationSeconds * 1000.0,
        NewProceduralComponents,
        MeshSectionCreationSeconds * 1000.0,
        CreatedMeshSections,
        MaterialSetupSeconds * 1000.0,
        MaterialSectionsProcessed);
    // Release the parsed JSON after the snapshot has been imported.
    CachedRoot.Reset();
    CachedRevision = INDEX_NONE;
   
    }
    void AOpenBVEObjectImporter::RequestTextureWithRecovery(
        const FString& TextureId,
        bool bIncludePixels)
    {
        if (TextureId.IsEmpty() ||
            FailedTextureIds.Contains(TextureId) ||
            PendingTextureDecodeIds.Contains(TextureId) ||
            DecodedTextures.Contains(TextureId) ||
            !IsValid(IpcActor))
        {
            return;
        }

        if (bIncludePixels)
        {
            TextureRequestsRequirePixels.Add(TextureId);
        }
        const bool bRequestPixels =
            bIncludePixels || TextureRequestsRequirePixels.Contains(TextureId);

        const double NowSeconds = FPlatformTime::Seconds();
        if (double* LastSent = TextureRequestLastSentSeconds.Find(TextureId))
        {
            // A request still waiting in the queue has not timed out; start
            // its clock once the queue has drained.
            if (IpcActor->HasQueuedTextureRequests())
            {
                *LastSent = NowSeconds;
                return;
            }

            const double ElapsedSeconds = NowSeconds - *LastSent;
            if (ElapsedSeconds < TextureRequestTimeoutSeconds)
            {
                return;
            }

            TextureRequestLastSentSeconds.Remove(TextureId);
            UE_LOG(
                LogTemp,
                Warning,
                TEXT("[OpenBVE Textures] Request timed out after %.1f seconds; retrying: %s"),
                ElapsedSeconds,
                *TextureId);
        }

        int32& Attempts = TextureRequestAttempts.FindOrAdd(TextureId);
        if (Attempts >= MaxTextureRequestAttempts)
        {
            FailedTextureIds.Add(TextureId);
            UE_LOG(
                LogTemp,
                Error,
                TEXT("[OpenBVE Textures] Giving up after %d request attempts; snapshot will continue without this texture: %s"),
                Attempts,
                *TextureId);
            return;
        }

        ++Attempts;
        TextureRequestLastSentSeconds.Add(TextureId, NowSeconds);
        IpcActor->RequestTexture(TextureId, bRequestPixels);
        UE_LOG(LogTemp, Display, TEXT("[OpenBVE Texture Timeline] UE_REQUEST UTC=%.6f ID=%s Attempt=%d IncludePixels=%d"), FPlatformTime::Seconds(), *TextureId, Attempts, bRequestPixels ? 1 : 0);

        UE_LOG(
            LogTemp,
            Display,
            TEXT("[OpenBVE Textures] Request attempt %d/%d | IncludePixels=%d | %s"),
            Attempts,
            MaxTextureRequestAttempts,
            bRequestPixels ? 1 : 0,
            *TextureId);
    }

    bool AOpenBVEObjectImporter::ParseTextureResponse(
        const FString& ResponseText)
    {
        TSharedPtr<FJsonObject> Root;

        const TSharedRef<TJsonReader<>> Reader =
            TJsonReaderFactory<>::Create(ResponseText);

        if (!FJsonSerializer::Deserialize(Reader, Root) ||
            !Root.IsValid())
        {
            UE_LOG(
                LogTemp,
                Error,
                TEXT("[OpenBVE Textures] Invalid response JSON.")
            );

            return false;
        }

        FString ResponseType;
        FString ResponseStatus;

        Root->TryGetStringField(TEXT("type"), ResponseType);
        Root->TryGetStringField(TEXT("status"), ResponseStatus);

        if (ResponseType != TEXT("texture") ||
            ResponseStatus != TEXT("ok"))
        {
            AppendBackgroundDiagnostic(FString::Printf(
                TEXT("Texture response rejected: Type='%s', Status='%s'."), *ResponseType, *ResponseStatus));
            FString Message;
            Root->TryGetStringField(TEXT("message"), Message);

            UE_LOG(
                LogTemp,
                Warning,
                TEXT("[OpenBVE Textures] Texture request unsuccessful: %s"),
                *Message
            );

            return false;
        }

        // The host wraps texture data inside the "texture" property.
        TSharedPtr<FJsonObject> Texture =
            GetObjectField(Root, TEXT("texture"));

        if (!Texture.IsValid())
        {
            UE_LOG(
                LogTemp,
                Error,
                TEXT("[OpenBVE Textures] Response has no texture object.")
            );

            return false;
        }

        FString TextureId;
        FString TexturePath;
        FString PixelFormat;
        FString PixelsBase64;

        double WidthNumber = 0.0;
        double HeightNumber = 0.0;
        double CurrentFrameNumber = 0.0;
        double TotalFramesNumber = 1.0;
        double FrameIntervalNumber = 0.0;

        if (!Texture->TryGetStringField(TEXT("textureId"), TextureId))
        {
            UE_LOG(
                LogTemp,
                Error,
                TEXT("[OpenBVE Textures] Response is missing textureId.")
            );
            return false;
        }

        // Receiving a response ends the in-flight wait, even if the remaining
        // payload is malformed. The snapshot retry path can then issue another request.
        TextureRequestLastSentSeconds.Remove(TextureId);

        if (!Texture->TryGetNumberField(TEXT("width"), WidthNumber) ||
            !Texture->TryGetNumberField(TEXT("height"), HeightNumber) ||
            !Texture->TryGetStringField(TEXT("pixelFormat"), PixelFormat))
        {
            UE_LOG(
                LogTemp,
                Error,
                TEXT("[OpenBVE Textures] Missing required texture fields for %s."),
                *TextureId
            );
            return false;
        }

        Texture->TryGetNumberField(TEXT("currentFrame"), CurrentFrameNumber);
        Texture->TryGetNumberField(TEXT("totalFrames"), TotalFramesNumber);
        Texture->TryGetNumberField(TEXT("frameInterval"), FrameIntervalNumber);
        // TexturePath is optional; processed or generated textures may not have one.
        Texture->TryGetStringField(TEXT("texturePath"), TexturePath);
        // Base64 pixels are optional for direct file-backed textures.
        Texture->TryGetStringField(TEXT("pixels"), PixelsBase64);

        if (TextureId == PendingBackgroundTextureId)
        {
            AppendBackgroundDiagnostic(FString::Printf(
                TEXT("Background texture response received: ID='%s', Path='%s', Size=%.0fx%.0f, Format='%s', Base64Chars=%d, Frames=%.0f/%.0f."),
                *TextureId, TexturePath.IsEmpty() ? TEXT("<none>") : *TexturePath,
                WidthNumber, HeightNumber, *PixelFormat, PixelsBase64.Len(),
                CurrentFrameNumber, TotalFramesNumber));
        }

        UE_LOG(
            LogTemp,
            Display,
            TEXT("[OpenBVE Texture Path] %s | %s"),
            UE_LOG(LogTemp, Display, TEXT("[OpenBVE Texture Timeline] UE_RESPONSE UTC=%.6f ID=%s Size=%.0fx%.0f HasPixels=%d Path=%s"), FPlatformTime::Seconds(), *TextureId, WidthNumber, HeightNumber, PixelsBase64.IsEmpty() ? 0 : 1, TexturePath.IsEmpty() ? TEXT("<none>") : *TexturePath);
            *TextureId,
            TexturePath.IsEmpty() ? TEXT("<no direct path>") : *TexturePath
        );

     

        if (TextureId.IsEmpty() ||
            WidthNumber <= 0.0 ||
            HeightNumber <= 0.0 ||
            WidthNumber > MAX_int32 ||
            HeightNumber > MAX_int32)
        {
            UE_LOG(
                LogTemp,
                Error,
                TEXT("[OpenBVE Textures] Invalid texture dimensions or ID.")
            );

            return false;
        }

        if (PixelFormat != TEXT("RGBA8") &&
            PixelFormat != TEXT("RGBA32"))
        {
            UE_LOG(
                LogTemp,
                Error,
                TEXT("[OpenBVE Textures] Unsupported pixel format: %s"),
                *PixelFormat
            );

            return false;
        }

        const int32 Width = static_cast<int32>(WidthNumber);
        const int32 Height = static_cast<int32>(HeightNumber);

        const int64 ExpectedBytes =
            static_cast<int64>(Width) *
            static_cast<int64>(Height) * 4;

        if (ExpectedBytes <= 0 ||
            ExpectedBytes > MAX_int32)
        {
            UE_LOG(
                LogTemp,
                Error,
                TEXT("[OpenBVE Textures] Texture dimensions exceed supported size.")
            );

            return false;
        }

        // Ignore duplicate responses while this texture is being decoded or is already ready.
        if (DecodedTextures.Contains(TextureId) ||
            CreatedTextures.Contains(TextureId) ||
            PendingTextureDecodeIds.Contains(TextureId))
        {
            return true;
        }

        PendingTextureDecodeIds.Add(TextureId);

        FOpenBVETexturePixels TextureMetadata;
        TextureMetadata.Width = Width;
        TextureMetadata.Height = Height;
        TextureMetadata.TexturePath = TexturePath;
        TextureMetadata.CurrentFrame = static_cast<int32>(CurrentFrameNumber);
        TextureMetadata.TotalFrames = FMath::Max(1, static_cast<int32>(TotalFramesNumber));
        TextureMetadata.FrameInterval = FrameIntervalNumber;

        // Load the module on the game thread. The module remains loaded while the
        // worker uses its image-wrapper factory; no UObject is accessed by the worker.
        IImageWrapperModule* ImageWrapperModule =
            &FModuleManager::LoadModuleChecked<IImageWrapperModule>(TEXT("ImageWrapper"));

        TSharedPtr<FOpenBVETextureDecodeQueue, ESPMode::ThreadSafe> ResultQueue =
            CompletedTextureDecodeQueue;

        TSharedPtr<FThreadSafeCounter, ESPMode::ThreadSafe> CompletedResultsCounter =
            CompletedTextureResultsPending;

        ++ActiveTextureDecodeJobs;

        Async(EAsyncExecution::ThreadPool,
            [TextureId,
             TexturePath,
             PixelsBase64,
             ExpectedBytes,
             TextureMetadata = MoveTemp(TextureMetadata),
             ImageWrapperModule,
             ResultQueue,
            CompletedResultsCounter]() mutable
            {
                const double DecodeStartSeconds = FPlatformTime::Seconds();
                FOpenBVETexturePixels Prepared = MoveTemp(TextureMetadata);
                TArray<uint8> DecodedPixels;
                bool bLoadedDirectly = false;

                if (!TexturePath.IsEmpty())
                {
                    int32 DirectWidth = 0;
                    int32 DirectHeight = 0;
                    TArray<uint8> DirectPixels;

                    bLoadedDirectly = LoadImageFileAsRGBA(
                        *ImageWrapperModule,
                        TexturePath,
                        DirectPixels,
                        DirectWidth,
                        DirectHeight,
                        Prepared.FileReadMs,
                        Prepared.ImageDecodeMs,
                        Prepared.SourceFileBytes);

                    if (bLoadedDirectly &&
                        DirectWidth == Prepared.Width &&
                        DirectHeight == Prepared.Height &&
                        DirectPixels.Num() == ExpectedBytes)
                    {
                        DecodedPixels = MoveTemp(DirectPixels);
                    }
                    else
                    {
                        bLoadedDirectly = false;
                    }
                }

                if (!bLoadedDirectly)
                {
                    if (PixelsBase64.IsEmpty())
                    {
                        Prepared.bNeedsFallback = true;
                    }
                    else
                    {
                        const double Base64DecodeStartSeconds = FPlatformTime::Seconds();
                        const bool bBase64Decoded =
                            FBase64::Decode(PixelsBase64, DecodedPixels);
                        Prepared.Base64DecodeMs =
                            (FPlatformTime::Seconds() - Base64DecodeStartSeconds) * 1000.0;

                        if (!bBase64Decoded || DecodedPixels.Num() != ExpectedBytes)
                        {
                            Prepared.bDecodeFailed = true;
                        }
                    }
                }

                if (!Prepared.bNeedsFallback && !Prepared.bDecodeFailed)
                {
                    const double AlphaScanStartSeconds = FPlatformTime::Seconds();
                    for (int32 PixelIndex = 0;
                        PixelIndex + 3 < DecodedPixels.Num();
                        PixelIndex += 4)
                    {
                        const uint8 Alpha = DecodedPixels[PixelIndex + 3];

                        if (Alpha == 0)
                        {
                            ++Prepared.TransparentPixelCount;
                        }
                        else if (Alpha < 255)
                        {
                            ++Prepared.SemiTransparentPixelCount;
                        }
                        else
                        {
                            ++Prepared.OpaquePixelCount;
                        }
                    }

                    Prepared.bHasTransparency =
                        Prepared.TransparentPixelCount > 0 ||
                        Prepared.SemiTransparentPixelCount > 0;
                    Prepared.RGBA = MoveTemp(DecodedPixels);
                    Prepared.AlphaScanMs =
                        (FPlatformTime::Seconds() - AlphaScanStartSeconds) * 1000.0;
                }
                Prepared.DecodeMs =
                    (FPlatformTime::Seconds() - DecodeStartSeconds) * 1000.0;

                if (Prepared.DecodeMs >= 50.0)
                {
                    UE_LOG(
                        LogTemp,
                        Warning,
                        TEXT("[OpenBVE PERF] TEXTURE_DECODE_DETAIL | %s | Path: %s | Dimensions: %dx%d | File: %.2f MiB | File read: %.2f ms | Image decode: %.2f ms | Base64 decode: %.2f ms | Alpha scan: %.2f ms | Total: %.2f ms"),
                        *TextureId,
                        *Prepared.TexturePath,
                        Prepared.Width,
                        Prepared.Height,
                        static_cast<double>(Prepared.SourceFileBytes) / (1024.0 * 1024.0),
                        Prepared.FileReadMs,
                        Prepared.ImageDecodeMs,
                        Prepared.Base64DecodeMs,
                        Prepared.AlphaScanMs,
                        Prepared.DecodeMs);
                }

                TSharedPtr<FOpenBVETextureDecodeResult, ESPMode::ThreadSafe> Result =
                    MakeShared<FOpenBVETextureDecodeResult, ESPMode::ThreadSafe>(
                        TextureId,
                        MoveTemp(Prepared));
                CompletedResultsCounter->Increment();
                ResultQueue->Enqueue(Result);
            });

        return true;
    }

    UTexture2D* AOpenBVEObjectImporter::CreateTextureFromPixels(
        const FString& TextureId,
        const FOpenBVETexturePixels& Pixels)
    {
        if (TextureId.IsEmpty() ||
            Pixels.Width <= 0 ||
            Pixels.Height <= 0)
        {
            return nullptr;
        }

        const int64 ExpectedBytes =
            static_cast<int64>(Pixels.Width) *
            static_cast<int64>(Pixels.Height) * 4;

        if (ExpectedBytes <= 0 ||
            ExpectedBytes > MAX_int32 ||
            Pixels.RGBA.Num() != static_cast<int32>(ExpectedBytes))
        {
            UE_LOG(
                LogTemp,
                Error,
                TEXT("[OpenBVE Textures] Invalid pixel data: %s"),
                *TextureId
            );

            return nullptr;
        }

        // Reuse an existing Unreal texture if available.
        if (TObjectPtr<UTexture2D>* Existing =
            CreatedTextures.Find(TextureId))
        {
            if (IsValid(Existing->Get()))
            {
                return Existing->Get();
            }
        }

        const double TextureCreateStartSeconds = FPlatformTime::Seconds();

        const double TextureAllocateStartSeconds = FPlatformTime::Seconds();
        UTexture2D* NewTexture = UTexture2D::CreateTransient(
            Pixels.Width,
            Pixels.Height,
            PF_R8G8B8A8
        );
        const double TextureAllocateMs =
            (FPlatformTime::Seconds() - TextureAllocateStartSeconds) * 1000.0;

        if (!NewTexture)
        {
            UE_LOG(
                LogTemp,
                Error,
                TEXT("[OpenBVE Textures] Failed to create UTexture2D: %s"),
                *TextureId
            );

            return nullptr;
        }

        const double TexturePixelSetupStartSeconds = FPlatformTime::Seconds();

        NewTexture->SRGB = true;

        //NewTexture->MipGenSettings = TMGS_NoMipmaps;

        NewTexture->NeverStream = true;

        // Copy the RGBA pixel data into the texture's first mip level.
        FTexturePlatformData* PlatformData = NewTexture->GetPlatformData();

        if (!PlatformData || PlatformData->Mips.Num() == 0)
        {
            UE_LOG(
                LogTemp,
                Error,
                TEXT("[OpenBVE Textures] Texture has no platform mip data: %s"),
                *TextureId
            );

            return nullptr;
        }

        FTexture2DMipMap& Mip = PlatformData->Mips[0];

        void* TextureMemory = Mip.BulkData.Lock(LOCK_READ_WRITE);

        if (!TextureMemory)
        {
            Mip.BulkData.Unlock();

            UE_LOG(
                LogTemp,
                Error,
                TEXT("[OpenBVE Textures] Could not lock texture memory: %s"),
                *TextureId
            );

            return nullptr;
        }

        FMemory::Memcpy(
            TextureMemory,
            Pixels.RGBA.GetData(),
            static_cast<SIZE_T>(ExpectedBytes)
        );

        Mip.BulkData.Unlock();

        const double TexturePixelSetupMs =
            (FPlatformTime::Seconds() - TexturePixelSetupStartSeconds) * 1000.0;

        // Submit pixel data and fence the render command stream. The UObject
        // can exist before its RHI resource is ready (notably during packaged startup).
        const double TextureUpdateStartSeconds = FPlatformTime::Seconds();
        NewTexture->UpdateResource();
        const double TextureUpdateSubmitMs =
            (FPlatformTime::Seconds() - TextureUpdateStartSeconds) * 1000.0;
        TSharedPtr<FRenderCommandFence> TextureFence = MakeShared<FRenderCommandFence>();
        TextureFence->BeginFence(FRenderCommandFence::ESyncDepth::RHIThread);
        CreatedTextures.Add(TextureId, NewTexture);
        TextureResourceFences.Add(TextureId, TextureFence);

        UE_LOG(LogTemp, Display,
            TEXT("[OpenBVE Texture Timeline] RESOURCE_SUBMITTED ID=%s Size=%dx%d UpdateResourceMs=%.3f"),
            *TextureId, Pixels.Width, Pixels.Height, TextureUpdateSubmitMs);
        const TArray<UMaterialInstanceDynamic*>* DayMaterials =
            PendingTextureMaterials.Find(TextureId);
        const TArray<UMaterialInstanceDynamic*>* NightMaterials =
            PendingNightTextureMaterials.Find(TextureId);
        const int32 DayMaterialCount = DayMaterials ? DayMaterials->Num() : 0;
        const int32 NightMaterialCount = NightMaterials ? NightMaterials->Num() : 0;
        const double MaterialBindingMs = 0.0; // Deferred until RESOURCE_READY.

        const double TextureCreateTotalMs =
            (FPlatformTime::Seconds() - TextureCreateStartSeconds) * 1000.0;

        if (TextureCreateTotalMs >= 2.0)
        {
            UE_LOG(
                LogTemp,
                Display,
                TEXT("[OpenBVE PERF] TEXTURE_CREATE_DETAIL | %s | %dx%d | %.2f MiB | Allocate: %.2f ms | Pixel setup/copy: %.2f ms | UpdateResource: %.2f ms | Material binding: %.2f ms (%d day, %d night) | Total: %.2f ms"),
                *TextureId,
                Pixels.Width,
                Pixels.Height,
                static_cast<double>(ExpectedBytes) / (1024.0 * 1024.0),
                TextureAllocateMs,
                TexturePixelSetupMs,
                TextureUpdateSubmitMs,
                MaterialBindingMs,
                DayMaterialCount,
                NightMaterialCount,
                TextureCreateTotalMs);
        }

        UE_LOG(
            LogTemp,
            Display,
            TEXT("[OpenBVE Textures] Created Unreal texture %s (%dx%d)."),
            *TextureId,
            Pixels.Width,
            Pixels.Height
        );

        return NewTexture;
    }
    
    bool AOpenBVEObjectImporter::IsTextureResourceReady(const FString& TextureId) const
    {
        const TObjectPtr<UTexture2D>* Texture = CreatedTextures.Find(TextureId);
        if (!Texture || !IsValid(Texture->Get()))
        {
            return false;
        }
        const TSharedPtr<FRenderCommandFence>* Fence = TextureResourceFences.Find(TextureId);
        return !Fence || !Fence->IsValid() || (*Fence)->IsFenceComplete();
    }

    void AOpenBVEObjectImporter::ApplyTextureToPendingMaterials(
        const FString& TextureId,
        UTexture2D* Texture)
    {
        if (!IsValid(Texture))
        {
            return;
        }

        TArray<UMaterialInstanceDynamic*>* Materials =
            PendingTextureMaterials.Find(TextureId);

        if (Materials)
        {
            for (UMaterialInstanceDynamic* MID : *Materials)
            {
                if (IsValid(MID))
                {
                    MID->SetTextureParameterValue(
                        TextureParameterName,
                        Texture);
                }
            }

            UE_LOG(
                LogTemp,
                Verbose,
                TEXT("[OpenBVE Materials] Applied texture %s to %d materials."),
                *TextureId,
                Materials->Num()
            );

            PendingTextureMaterials.Remove(TextureId);
        }

        // Process the fallback queue independently: a material may be waiting
        // for the nighttime fallback even if it is not in the daytime queue.
        TArray<UMaterialInstanceDynamic*>* NightFallbackMaterials =
            PendingNightTextureFallbackMaterials.Find(TextureId);

        if (NightFallbackMaterials)
        {
            int32 AppliedFallbackCount = 0;

            for (UMaterialInstanceDynamic* MID : *NightFallbackMaterials)
            {
                if (IsValid(MID))
                {
                    MID->SetTextureParameterValue(
                        NightTextureParameterName,
                        Texture);
                    ++AppliedFallbackCount;
                }
            }

            UE_LOG(
                LogTemp,
                Verbose,
                TEXT("[OpenBVE Materials] Applied daytime fallback as nighttime texture %s to %d materials."),
                *TextureId,
                AppliedFallbackCount);

            PendingNightTextureFallbackMaterials.Remove(TextureId);
        }
    }

    void AOpenBVEObjectImporter::ApplyNightTextureToPendingMaterials(
        const FString& TextureId,
        UTexture2D* Texture)
    {
        if (!IsValid(Texture))
        {
            return;
        }

        TArray<UMaterialInstanceDynamic*>* Materials =
            PendingNightTextureMaterials.Find(TextureId);

        if (!Materials)
        {
            return;
        }

        for (UMaterialInstanceDynamic* MID : *Materials)
        {
            if (IsValid(MID))
            {
                MID->SetTextureParameterValue(
                    NightTextureParameterName,
                    Texture);
            }
        }

        UE_LOG(
            LogTemp,
            Verbose,
            TEXT("[OpenBVE Materials] Applied nighttime texture %s to %d materials."),
            *TextureId,
            Materials->Num()
        );

        PendingNightTextureMaterials.Remove(TextureId);
    }