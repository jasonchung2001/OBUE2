using OpenBVEMigration.Communication;

using System;
using System.Diagnostics;
using System.IO;
using System.IO.Pipes;
using System.Runtime.Serialization.Json;
using System.Text;
using System.Threading;

using OpenBVESimulationHost.Protocol;
using OpenBVESimulationHost.Simulation;

namespace OpenBVESimulationHost.Transport
{
    public sealed class NamedPipeHost
    {
        private readonly string pipeName;
        private readonly ISimulationAdapter simulation;

        private long sequence;

        public NamedPipeHost(
            string name,
            ISimulationAdapter adapter)
        {
            pipeName = name;
            simulation = adapter;
        }

        public void Run(CancellationToken cancellationToken)
        {
            Console.WriteLine(
                "Starting Unreal IPC server: " + pipeName);

            while (!cancellationToken.IsCancellationRequested)
            {
                using (var pipe = new NamedPipeServerStream(
                    pipeName,
                    PipeDirection.InOut,
                    1,
                    PipeTransmissionMode.Byte,
                    PipeOptions.None,
                    1 << 20,
                    1 << 20))
                {
                    using (cancellationToken.Register(() =>
                    {
                        try { pipe.Dispose(); }
                        catch { }
                    }))
                    {
                        try
                        {
                            Console.WriteLine(
                                "Waiting for Unreal Engine...");

                            pipe.WaitForConnection();

                            if (cancellationToken.IsCancellationRequested)
                                break;

                            Console.WriteLine(
                                "Unreal Engine connected!");

                            // A new Unreal client has an empty mesh cache.
                            simulation.ResetConnection();

                            HandleClient(pipe, cancellationToken);
                        }
                        catch (Exception ex)
                        {
                            if (cancellationToken.IsCancellationRequested)
                                break;

                            Console.WriteLine(
                                "IPC connection error: " + ex.Message);
                        }
                    }
                }
            }

            Console.WriteLine("Unreal IPC server stopped.");
        }

        private void HandleClient(
            NamedPipeServerStream pipe,
            CancellationToken cancellationToken)
        {
            using (var reader = new StreamReader(
                pipe, Encoding.UTF8, false, 64 * 1024, true))
            using (var writer = new StreamWriter(
                pipe, new UTF8Encoding(false), 64 * 1024, true))
            {
                writer.AutoFlush = false;

                while (pipe.IsConnected &&
                       !cancellationToken.IsCancellationRequested)
                {
                    string json;

                    try
                    {
                        json = reader.ReadLine();
                    }
                    catch (IOException)
                    {
                        break;
                    }

                    if (json == null)
                        break;

                    try
                    {
                        UnrealRequest request =
                            Deserialize<UnrealRequest>(json);

                        if (request?.Type != null &&
    (request.Type.EndsWith("ObjectSnapshot", StringComparison.Ordinal) ||
     request.Type == "getOtherTrainStates" ||
     request.Type == "getStaticObjectStateUpdates"))
                        {
                            var snapshotTimer = Stopwatch.StartNew();
                            bool isTfoSnapshot = request.Type == "getTFOObjectSnapshot";
                            if (isTfoSnapshot)
                                Console.WriteLine("[HOST TFO IPC] Forwarding TFO snapshot request to OpenBVE.");

                            try
                            {
                                // Flush any text written through StreamWriter before
                                // writing the raw UTF-8 response to the underlying pipe.
                                writer.Flush();
                                long responseBytes = simulation.CopyRawSnapshot(
                                    request.Type,
                                    pipe);
                                pipe.Flush();

                                Console.WriteLine(
                                    "[HOST IPC PERF] " + request.Type +
                                    " | Total: " + snapshotTimer.Elapsed.TotalMilliseconds.ToString("F1") + " ms" +
                                    " | Bytes streamed: " + responseBytes +
                                    " | Chunk size: 65536");
                                if (isTfoSnapshot)
                                    Console.WriteLine("[HOST TFO IPC] Response frame forwarded | Bytes=" +
                                        responseBytes + " | ElapsedMs=" +
                                        snapshotTimer.Elapsed.TotalMilliseconds.ToString("F1"));
                            }
                            catch (Exception ex)
                            {
                                if (isTfoSnapshot)
                                    Console.WriteLine("[HOST TFO IPC] Forwarding failed | " + ex);
                                throw;
                            }
                            continue;
                        }

                        var handleTimer = Stopwatch.StartNew();
                        UnrealResponse response = HandleRequest(request);
                        response.SessionGeneration = simulation.SessionGeneration;
                        handleTimer.Stop();

                        WriteResponse(
                            writer,
                            response,
                            request.Type,
                            handleTimer.Elapsed.TotalMilliseconds);
                    }
                    catch (PartialFrameException ex)
                    {
                        // Unreal received part of a frame: only a new connection recovers.
                        Console.WriteLine("[HOST IPC] Partial response frame | " + ex.Message);
                        break;
                    }
                    catch (Exception ex)
                    {
                        UnrealResponse error = new UnrealResponse
                        {
                            Type = "error",
                            Status = "error",
                            Message = ex.Message
                        };

                        WriteResponse(
                            writer,
                            error,
                            "error",
                            0.0);
                    }
                }
            }

            Console.WriteLine("Unreal Engine disconnected.");
        }

        private static void WriteResponse(
            StreamWriter writer,
            UnrealResponse response,
            string requestType,
            double handleMs)
        {
            var serializeTimer = Stopwatch.StartNew();
            string json = Serialize(response);
            serializeTimer.Stop();

            var writeTimer = Stopwatch.StartNew();
            // Responses are framed; nothing is ever written through the text writer.
            Framing.Write(writer.BaseStream, json);
            writeTimer.Stop();

            if (requestType != "getState")
                Console.WriteLine(
                "[HOST IPC PERF] " + requestType +
                " | Handle: " + handleMs.ToString("F1") + " ms" +
                " | Serialize: " + serializeTimer.Elapsed.TotalMilliseconds.ToString("F1") + " ms" +
                " | Write+flush: " + writeTimer.Elapsed.TotalMilliseconds.ToString("F1") + " ms" +
                " | Characters: " + json.Length);
        }

        private UnrealResponse HandleRequest(UnrealRequest request)
        {
            if (request == null ||
                string.IsNullOrEmpty(request.Type))
            {
                return new UnrealResponse
                {
                    Type = "error",
                    Status = "error",
                    Message = "Invalid request."
                };
            }

            if (request.Type == "ping")
            {
                return new UnrealResponse
                {
                    Type = "pong",
                    Status = "ok",
                    Message = "Migration host is running.",
                    SessionGeneration = simulation.SessionGeneration
                };
            }

            if (request.Type == "getState")
            {
                SimulationState state =
                    simulation.ReadState(++sequence);

                return new UnrealResponse
                {
                    Type = "state",
                    Status = "ok",
                    State = state
                };
            }

            if (request.Type == "getStaticObjectSnapshot")
            {
                StaticObjectSnapshot snapshot =
                    simulation.ReadStaticObjectSnapshot();

                return new UnrealResponse
                {
                    Type = "staticObjectSnapshot",
                    Status = "ok",
                    StaticObjects = snapshot
                };
            }
            if (request.Type == "getDynamicObjectSnapshot")
            {
                StaticObjectSnapshot snapshot =
                    simulation.ReadDynamicObjectSnapshot();

                return new UnrealResponse
                {
                    Type = "dynamicObjectSnapshot",
                    Status = "ok",
                    DynamicObjects = snapshot
                };
            }

            if (request.Type == "getTrainObjectSnapshot")
            {
                StaticObjectSnapshot snapshot =
                    simulation.ReadTrainObjectSnapshot();

                return new UnrealResponse
                {
                    Type = "trainObjectSnapshot",
                    Status = "ok",
                    TrainObjects = snapshot
                };
            }

            if (request.Type == "getTFOObjectSnapshot")
            {
                StaticObjectSnapshot snapshot = simulation.ReadTFOObjectSnapshot();
                return new UnrealResponse
                {
                    Type = "tfoObjectSnapshot",
                    Status = "ok",
                    DynamicObjects = snapshot
                };
            }

            if (request.Type == "getTexture")
            {
                TextureData texture =
    simulation.ReadTexture(
        request.TextureId,
        request.IncludePixels);

                return new UnrealResponse
                {
                    Type = "texture",
                    Status = texture == null ? "unavailable" : "ok",
                    Texture = texture
                };
            }

            if (request.Type == "setHandles")
            {
                simulation.Apply(
                    SimulationCommand.SetHandles(
                        request.PowerNotch,
                        request.BrakeNotch,
                        request.Reverser));

                return new UnrealResponse
                {
                    Type = "ack",
                    Status = "ok",
                    Message = "Handle command applied."
                };
            }

            return new UnrealResponse
            {
                Type = "error",
                Status = "error",
                Message = "Unknown request type: " + request.Type
            };
        }

        private static T Deserialize<T>(string json)
        {
            var serializer =
                new DataContractJsonSerializer(typeof(T));

            using (var stream = new MemoryStream(
                Encoding.UTF8.GetBytes(json)))
            {
                return (T)serializer.ReadObject(stream);
            }
        }

        private static string Serialize<T>(T value)
        {
            var serializer =
                new DataContractJsonSerializer(typeof(T));

            using (var stream = new MemoryStream())
            {
                serializer.WriteObject(stream, value);

                return Encoding.UTF8.GetString(
                    stream.ToArray());
            }
        }
    }
}
