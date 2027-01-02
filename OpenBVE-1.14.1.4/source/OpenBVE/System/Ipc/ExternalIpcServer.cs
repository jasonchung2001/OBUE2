
using System;
using System.Collections.Concurrent;
using System.Collections.Generic;
using System.Drawing;
using System.Drawing.Imaging;
using System.IO;
using System.IO.Pipes;
using System.Linq;
using System.Runtime.InteropServices;
using System.Runtime.Serialization;
using System.Runtime.Serialization.Json;
using System.Security.Cryptography;
using System.Text;
using System.Threading;
using LibRender2.Trains;
using OpenBveApi.Interface;
using OpenBveApi.Objects;
using OpenBveApi.Textures;
using TrainManager;
using TrainManager.Car;
using TrainManager.Trains;
using static OpenBve.TrainManager;
using static OpenBve.TrainManager.PlayerTrainState;

namespace OpenBve
{
	internal static class ExternalIpcServer
	{

		private static void LogPanelDebug(string message)
		{
			try
			{
				string path = Path.Combine(
					Path.GetTempPath(),
					"OpenBVE_PanelDebug.log");

				File.AppendAllText(
					path,
					DateTime.Now.ToString("HH:mm:ss.fff") +
					" " + message + Environment.NewLine);
			}
			catch
			{
				// Diagnostic logging must not interrupt the simulation.
			}
		}
		private static void LogTextureExport(string message)
		{
			try
			{
				string path = Path.Combine(
					Path.GetTempPath(),
					"OpenBVE_TextureExport.log");

				File.AppendAllText(
					path,
					DateTime.Now.ToString("HH:mm:ss.fff") +
					" " + message + Environment.NewLine);
			}
			catch
			{
				// Diagnostic logging must not interrupt the simulation.
			}
		}

		private static readonly object TFOLogLock = new object();

		private static void LogTFOIpc(string message)
		{
			try
			{
				string path = Path.Combine(Path.GetTempPath(), "OpenBVE_TFO_IPC.log");
				lock (TFOLogLock)
				{
					File.AppendAllText(path, DateTime.Now.ToString("yyyy-MM-dd HH:mm:ss.fff") +
						" " + message + Environment.NewLine);
				}
			}
			catch
			{
				// Diagnostics must never interrupt the simulation.
			}
		}

		private static readonly object StateLock = new object();

		private static bool hasLoggedPanelDiagnostics;
		private static TrainManager.PlayerTrainState latestTrainState;
		private static CameraWorldState latestCameraState;

		private static TrainManager.PlayerTrainState pendingTrainState;

		public static void RefreshTrainState()
		{
			TrainManager.PlayerTrainState state = null;

			if (Program.TrainManager != null)
			{
				state = Program.TrainManager.GetPlayerTrainState();
			}

			// Published together with the camera, by RefreshCameraState.
			pendingTrainState = state;

			RefreshOtherTrainStates();
		}
		// Other trains (AI and Track Following Objects), sampled once per frame.
		private static readonly Dictionary<CarBase, int> OtherCarKeys = new Dictionary<CarBase, int>();
		private static readonly System.Diagnostics.Stopwatch OtherClock = System.Diagnostics.Stopwatch.StartNew();
		private static double latestOtherTime;
		private static double[] latestOtherCars = new double[0];

		private static IEnumerable<TrainBase> OtherTrains()
		{
			var manager = Program.TrainManager;
			if (manager == null)
			{
				return Enumerable.Empty<TrainBase>();
			}

			return manager.Trains.Concat(manager.TFOs.OfType<TrainBase>())
				.Where(t => t != null && t.Cars != null && t != TrainManagerBase.PlayerTrain);
		}

		private static void RefreshOtherTrainObjectMaps(IEnumerable<ObjectState> visibleDynamicObjects = null)
		{
			TrainObjectCar.Clear();
			OtherStaticParts.Clear();
			TFOObjectCar.Clear();
			TFOStaticParts.Clear();
			var manager = Program.TrainManager;
			var tfoTrains = manager == null ? new HashSet<TrainBase>() : new HashSet<TrainBase>(manager.TFOs.OfType<TrainBase>());
			foreach (var train in OtherTrains())
			{
				bool isTFO = tfoTrains.Contains(train);
				foreach (var car in train.Cars)
				{
					if (car == null) continue;
					var parts = new List<ObjectState>();
					var unused = new HashSet<ObjectState>();
					AddCarSectionObjects(parts, unused, car, CarSectionType.Exterior, false);
					AddRunningGear(parts, car);
					int key = OtherCarKey(car);
					foreach (var part in parts)
					{
						TrainObjectCar[part] = key;
						if (isTFO) TFOObjectCar[part] = key;
					}
					foreach (var element in car.CarSections.Values
						.SelectMany(x => x.Groups ?? Enumerable.Empty<ElementsGroup>().ToArray())
						.SelectMany(g => g.Elements ?? new AnimatedObject[0]))
					{
						if (element?.internalObject != null && IsStaticElement(element))
						{
							OtherStaticParts.Add(element.internalObject);
							if (isTFO) TFOStaticParts.Add(element.internalObject);
						}
					}
				}
			}

			// Share one mesh/texture preparation pipeline between TFO parts and
			// visible animated scenery. Keep already-cached dynamic prototypes while
			// they remain registered with the renderer, even when temporarily off-screen.
			var activeSceneryMeshes = new HashSet<StaticObject>(TFOObjectCar.Keys
				.Where(state => state != null && state.Prototype != null && state.Prototype.Mesh != null)
				.Select(state => state.Prototype));
			if (Program.Renderer != null && Program.Renderer.DynamicObjectStates != null)
			{
				foreach (ObjectState state in Program.Renderer.DynamicObjectStates)
				{
					if (state?.Prototype != null && state.Prototype.Mesh != null)
						activeSceneryMeshes.Add(state.Prototype);
				}
			}
			foreach (StaticObject cachedPrototype in TFOMeshDefinitionCache.Keys.ToList())
			{
				if (!activeSceneryMeshes.Contains(cachedPrototype))
				{
					TFOMeshDefinitionCache.Remove(cachedPrototype);
					TFOPendingTextureCounts.Remove(cachedPrototype);
				}
			}

			// Drop queued work for prototypes that have left the active TFO set.
			if (PendingTFOTextures.Count > 0)
			{
				var activeTextureJobs = PendingTFOTextures
					.Where(job => job != null && job.Prototype != null && activeSceneryMeshes.Contains(job.Prototype))
					.ToList();
				PendingTFOTextures.Clear();
				foreach (PendingTFOTextureRegistration job in activeTextureJobs)
				{
					PendingTFOTextures.Enqueue(job);
				}
			}

			// Queue TFO definitions before visibility filtering, then prepare only a
			// small number per frame. RegisterTexture may decode/copy pixel data, so
			// doing every newly discovered prototype in one frame caused spawn stalls.
			// TFOObjectCar contains every component on every other train, including
			// thousands of objects far outside the current view. Preparing all of
			// them at spawn time creates a large mesh/texture backlog and delays
			// visible objects. Queue TFO prototypes only when at least one instance
			// is currently visible; newly visible instances will enqueue their
			// prototypes on the next snapshot request.
			IEnumerable<ObjectState> visibleTFOObjects =
				TFOObjectCar.Keys.Where(state =>
					state != null &&
					Program.Renderer.VisibleObjects.Objects.ContainsKey(state));

			foreach (ObjectState state in visibleTFOObjects.Concat(visibleDynamicObjects ?? Enumerable.Empty<ObjectState>()))
			{
				StaticObject prototype = state?.Prototype;
				if (prototype == null || prototype.Mesh == null ||
					TFOMeshDefinitionCache.ContainsKey(prototype) ||
					!QueuedTFOMeshDefinitions.Add(prototype))
				{
					continue;
				}
				PendingTFOMeshDefinitions.Enqueue(prototype);
			}

			int preparedThisFrame = 0;
			var preparationClock = System.Diagnostics.Stopwatch.StartNew();
			while (preparedThisFrame < TFOMeshPreparationBudgetPerFrame &&
				PendingTFOMeshDefinitions.Count > 0)
			{
				StaticObject prototype = PendingTFOMeshDefinitions.Dequeue();
				QueuedTFOMeshDefinitions.Remove(prototype);
				if (prototype == null || prototype.Mesh == null ||
					!activeSceneryMeshes.Contains(prototype) || TFOMeshDefinitionCache.ContainsKey(prototype))
				{
					continue;
				}

				if (!MeshIds.TryGetValue(prototype, out int meshId))
				{
					meshId = NextMeshId++;
					MeshIds.Add(prototype, meshId);
				}

				var meshClock = System.Diagnostics.Stopwatch.StartNew();
				TFOMeshDefinitionCache.Add(prototype, BuildTFOMeshDefinition(prototype, meshId, true));
				meshClock.Stop();
				preparedThisFrame++;
				LogTFOIpc("Scenery mesh pre-cache | MeshId=" + meshId +
					" | Vertices=" + prototype.Mesh.Vertices.Length +
					" | Faces=" + prototype.Mesh.Faces.Length +
					" | ElapsedMs=" + meshClock.Elapsed.TotalMilliseconds.ToString("F2"));
			}
			preparationClock.Stop();
			if (preparedThisFrame > 0)
			{
				LogTFOIpc("Scenery mesh pre-cache frame | Prepared=" + preparedThisFrame +
					" | Pending=" + PendingTFOMeshDefinitions.Count +
					" | ElapsedMs=" + preparationClock.Elapsed.TotalMilliseconds.ToString("F2"));
			}

			int texturesRegistered = 0;
			var textureClock = System.Diagnostics.Stopwatch.StartNew();
			while (PendingTFOTextures.Count > 0 &&
				(texturesRegistered == 0 || textureClock.Elapsed.TotalMilliseconds < TFOTextureRegistrationBudgetMilliseconds))
			{
				PendingTFOTextureRegistration pending = PendingTFOTextures.Dequeue();
				if (pending == null || pending.Prototype == null || !activeSceneryMeshes.Contains(pending.Prototype)) continue;
				var registrationClock = System.Diagnostics.Stopwatch.StartNew();
				string textureId = RegisterTexture(pending.Texture);
				registrationClock.Stop();
				if (pending.IsNighttime) pending.Material.NighttimeTextureId = textureId;
				else pending.Material.DaytimeTextureId = textureId;
				if (TFOPendingTextureCounts.TryGetValue(pending.Prototype, out int remaining))
				{
					remaining--;
					if (remaining <= 0) TFOPendingTextureCounts.Remove(pending.Prototype);
					else TFOPendingTextureCounts[pending.Prototype] = remaining;
				}
				texturesRegistered++;
				LogTFOIpc("Scenery texture pre-cache | MeshId=" + (MeshIds.TryGetValue(pending.Prototype, out int textureMeshId) ? textureMeshId : -1) +
					" | Kind=" + (pending.IsNighttime ? "Night" : "Day") +
					" | Size=" + pending.Texture.Size.X + "x" + pending.Texture.Size.Y +
					" | TextureId=" + (textureId ?? "<null>") +
					" | ElapsedMs=" + registrationClock.Elapsed.TotalMilliseconds.ToString("F2"));
			}
			textureClock.Stop();
			if (texturesRegistered > 0) LogTFOIpc("Scenery texture pre-cache update | Registered=" + texturesRegistered + " | Pending=" + PendingTFOTextures.Count + " | ElapsedMs=" + textureClock.Elapsed.TotalMilliseconds.ToString("F2"));
		}

		private static int OtherCarKey(CarBase car)
		{
			if (!OtherCarKeys.TryGetValue(car, out int key))
			{
				key = OtherCarKeys.Count;
				OtherCarKeys[car] = key;
			}

			return key;
		}

		private static void RefreshOtherTrainStates()
		{
			// Ten numbers per car: key, position, forward, up (the car body frame).
			var cars = new List<double>();
			foreach (var train in OtherTrains())
			{
				foreach (var car in train.Cars)
				{
					if (car == null)
					{
						continue;
					}

					var direction = car.FrontAxle.Follower.WorldPosition - car.RearAxle.Follower.WorldPosition;
					double lengthSquared = direction.NormSquared();
					if (lengthSquared == 0.0)
					{
						continue;
					}

					direction *= 1.0 / Math.Sqrt(lengthSquared);
					var origin = 0.5 * (car.FrontAxle.Follower.WorldPosition + car.RearAxle.Follower.WorldPosition);
					origin -= direction * (0.5 * (car.FrontAxle.Position + car.RearAxle.Position));

					cars.AddRange(new double[]
					{
						OtherCarKey(car), origin.X, origin.Y, origin.Z,
						direction.X, direction.Y, direction.Z, car.Up.X, car.Up.Y, car.Up.Z
					});
				}
			}

			lock (StateLock)
			{
				latestOtherTime = OtherClock.Elapsed.TotalSeconds;
				latestOtherCars = cars.ToArray();
			}
		}

		public static void RefreshCameraState()
		{
			if (Program.Renderer == null)
			{
				return;
			}

			var camera = Program.Renderer.Camera;

			CameraWorldState state = new CameraWorldState
			{
				X = camera.AbsolutePosition.X,
				Y = camera.AbsolutePosition.Y,
				Z = camera.AbsolutePosition.Z,

				DirectionX = camera.AbsoluteDirection.X,
				DirectionY = camera.AbsoluteDirection.Y,
				DirectionZ = camera.AbsoluteDirection.Z,

				UpX = camera.AbsoluteUp.X,
				UpY = camera.AbsoluteUp.Y,
				UpZ = camera.AbsoluteUp.Z,

				SideX = camera.AbsoluteSide.X,
				SideY = camera.AbsoluteSide.Y,
				SideZ = camera.AbsoluteSide.Z,

				VerticalViewingAngle = camera.VerticalViewingAngle,
				HorizontalViewingAngle = camera.HorizontalViewingAngle,

				IsInterior =
	camera.CurrentMode == OpenBveApi.Runtime.CameraViewMode.Interior ||
	camera.CurrentMode == OpenBveApi.Runtime.CameraViewMode.InteriorLookAhead
			};

			// One lock for both: the state pipe must never pair a new train
			// position with the previous frame's camera.
			lock (StateLock)
			{
				latestTrainState = pendingTrainState;
				latestCameraState = state;
			}
		}
		private static readonly object TextureLock = new object();

		private static readonly BlockingCollection<PngExportJob> PngExportQueue =
			new BlockingCollection<PngExportJob>(new ConcurrentQueue<PngExportJob>(), 16);
		private static readonly Thread PngExportWorker = StartPngExportWorker();

		private sealed class PngExportJob
		{
			public byte[] Rgba;
			public int Width;
			public int Height;
			public string FinalPath;
			public TextureExportData Export;
			public long EnqueuedTimestamp;
		}

		private static Thread StartPngExportWorker()
		{
			Thread worker = new Thread(ProcessPngExportQueue);
			worker.IsBackground = true;
			worker.Name = "OpenBVE IPC texture PNG exporter";
			worker.Start();
			return worker;
		}

		private static void ProcessPngExportQueue()
		{
			foreach (PngExportJob job in PngExportQueue.GetConsumingEnumerable())
			{
				var clock = System.Diagnostics.Stopwatch.StartNew();
				double queueWaitMs =
					(System.Diagnostics.Stopwatch.GetTimestamp() - job.EnqueuedTimestamp) *
					1000.0 / System.Diagnostics.Stopwatch.Frequency;
				string temporaryPath = job.FinalPath + ".tmp." + Guid.NewGuid().ToString("N");
				bool success = false;
				try
				{
					if (File.Exists(job.FinalPath))
					{
						success = true;
					}
					else if (SaveRgbaTextureAsPng(job.Rgba, job.Width, job.Height, temporaryPath))
					{
						try
						{
							File.Move(temporaryPath, job.FinalPath);
							success = true;
						}
						catch (IOException)
						{
							// Another export may have produced the same content-addressed file.
							success = File.Exists(job.FinalPath);
						}
					}
				}
				catch (Exception ex)
				{
					LogTextureExport("Background PNG worker failed: " + ex.Message);
				}
				finally
				{
					try { if (File.Exists(temporaryPath)) File.Delete(temporaryPath); } catch { }
				}

				lock (TextureLock)
				{
					if (success)
					{
						job.Export.TexturePath = job.FinalPath;
					}
					else
					{
						// Preserve the previous pixel-transfer fallback if disk export fails.
						job.Export.TexturePath = null;
						job.Export.PixelsBase64 = Convert.ToBase64String(job.Rgba);
					}
					job.Export.IsPending = false;
				}
				clock.Stop();
				LogTFOIpc("Texture PNG background completion | Size=" + job.Width + "x" + job.Height +
					" | Success=" + success +
					" | QueueWaitMs=" + queueWaitMs.ToString("F2") +
					" | EncodeWriteMs=" + clock.Elapsed.TotalMilliseconds.ToString("F2"));
				job.Rgba = null;
			}
		}


		private static readonly Dictionary<string, TextureExportData>
			ExportedTextures = new Dictionary<string, TextureExportData>();

		private static readonly Dictionary<string, string>
			TextureHashToId = new Dictionary<string, string>();

		private static readonly Dictionary<Texture, Dictionary<int, string>>
	TextureFrameIds = new Dictionary<Texture, Dictionary<int, string>>();

		private static int NextTextureId = 0;

		private static readonly Dictionary<StaticObject, int>
	MeshIds = new Dictionary<StaticObject, int>();

		private static int NextMeshId = 0;

		// Geometry/material definitions for every TFO car part, prepared before visibility filtering.
		private static readonly Dictionary<StaticObject, StaticMeshData> TFOMeshDefinitionCache =
			new Dictionary<StaticObject, StaticMeshData>();
		// TFO mesh/texture preparation is spread across frames to avoid a large
		// synchronous burst when a train is first discovered.
		private static readonly Queue<StaticObject> PendingTFOMeshDefinitions = new Queue<StaticObject>();
		private static readonly HashSet<StaticObject> QueuedTFOMeshDefinitions = new HashSet<StaticObject>();
		private const int TFOMeshPreparationBudgetPerFrame = 1;
		// Soft wall-clock budget for TFO texture registration. At least one valid
		// texture is processed per update to guarantee queue progress; additional
		// textures are processed only while this budget remains.
		private const double TFOTextureRegistrationBudgetMilliseconds = 5.0;

		private sealed class PendingTFOTextureRegistration
		{
			public StaticObject Prototype;
			public Texture Texture;
			public StaticMaterialData Material;
			public bool IsNighttime;
		}

		private static readonly Queue<PendingTFOTextureRegistration> PendingTFOTextures =
			new Queue<PendingTFOTextureRegistration>();
		private static readonly Dictionary<StaticObject, int> TFOPendingTextureCounts =
			new Dictionary<StaticObject, int>();

		// Static mesh definitions are periodically resent because the server cannot
		// know whether a large snapshot response reached Unreal successfully.
		private static readonly Dictionary<int, int> SentStaticMeshDefinitionTicks =
			new Dictionary<int, int>();
		private const int StaticMeshDefinitionResendMilliseconds = 10000;

		private const double StaticUpdateBuildBudgetMilliseconds = 20.0;

		private static bool NeedsStaticMeshDefinition(StaticObject prototype)
		{
			return !MeshIds.TryGetValue(prototype, out int meshId) ||
				!SentStaticMeshDefinitionTicks.TryGetValue(meshId, out int lastSent) ||
				unchecked(Environment.TickCount - lastSent) >= StaticMeshDefinitionResendMilliseconds;
		}

		private static bool ShouldSendStaticMeshDefinition(int meshId)
		{
			int now = Environment.TickCount;
			if (SentStaticMeshDefinitionTicks.TryGetValue(meshId, out int lastSent) &&
				unchecked(now - lastSent) < StaticMeshDefinitionResendMilliseconds)
			{
				return false;
			}

			SentStaticMeshDefinitionTicks[meshId] = now;
			return true;
		}
		// The Unreal importer caches definitions, so train meshes are sent once per connection.
		private static readonly HashSet<int> SentTrainMeshIds = new HashSet<int>();

		private static readonly HashSet<int> SentMeshIds = new HashSet<int>();

		// Dynamic scenery instances keep stable IDs across successive snapshots.
		private static readonly Dictionary<ObjectState, int> StaticInstanceIds =
			new Dictionary<ObjectState, int>();
		private static int NextStaticInstanceId = 0;

		private sealed class StaticLifecycleState
		{
			public StaticObject Prototype;
			public double[] Transform;
			public int Blend;
		}
		private static readonly Dictionary<ObjectState, StaticLifecycleState> StaticLifecycle =
			new Dictionary<ObjectState, StaticLifecycleState>();
		private static readonly Dictionary<ObjectState, int> DynamicInstanceIds =
			new Dictionary<ObjectState, int>();
		private static int NextDynamicInstanceId = 1000000;
		private static readonly Dictionary<ObjectState, int> TFOInstanceIds = new Dictionary<ObjectState, int>();
		private static int NextTFOInstanceId = 3000000;
		private static readonly Dictionary<ObjectState, int> TrainInstanceIds =
			new Dictionary<ObjectState, int>();
		private static int NextTrainInstanceId = 0;
		private static readonly Dictionary<ObjectState, int> CabInstanceIds = new Dictionary<ObjectState, int>();
		private static int NextCabInstanceId = 2000000;
		// Cab parts with no animation, and the day/night blend they were last sent with.
		// Dynamic definitions are retried because a snapshot can be lost or a channel can reconnect.
		private static readonly Dictionary<int, int> SentDynamicMeshDefinitionTicks =
			new Dictionary<int, int>();

		private static bool ShouldSendDynamicMeshDefinition(int meshId)
		{
			int now = Environment.TickCount;
			if (SentDynamicMeshDefinitionTicks.TryGetValue(meshId, out int lastSent) &&
				unchecked(now - lastSent) < StaticMeshDefinitionResendMilliseconds)
			{
				return false;
			}

			SentDynamicMeshDefinitionTicks[meshId] = now;
			return true;
		}

		private static bool ShouldSendTFOMeshDefinition(int meshId)
		{
			int now = Environment.TickCount;
			if (SentTFOMeshDefinitionTicks.TryGetValue(meshId, out int lastSent) && unchecked(now - lastSent) < StaticMeshDefinitionResendMilliseconds) return false;
			SentTFOMeshDefinitionTicks[meshId] = now;
			return true;
		}
		private static readonly HashSet<ObjectState> StaticCabObjects = new HashSet<ObjectState>();
		private static readonly Dictionary<ObjectState, int> SentStaticCab = new Dictionary<ObjectState, int>();

		// What was last sent for each animated scenery part, so unchanged ones can be left out.
		private sealed class SentScenery
		{
			public StaticObject Prototype;
			public double[] Matrix;
			public int Blend;
			public int Tick;
		}
		private static readonly Dictionary<ObjectState, SentScenery> SentDynamic = new Dictionary<ObjectState, SentScenery>();
		private static readonly Dictionary<ObjectState, SentScenery> SentTFO = new Dictionary<ObjectState, SentScenery>();
		private static readonly Dictionary<int, int> SentTFOMeshDefinitionTicks = new Dictionary<int, int>();

		private static bool SceneryUnchanged(ObjectState state, int instanceId, bool bTFO = false)
		{
			var m = state.ModelMatrix;
			double[] matrix =
			{
				m.Row0.X, m.Row0.Y, m.Row0.Z, m.Row0.W, m.Row1.X, m.Row1.Y, m.Row1.Z, m.Row1.W,
				m.Row2.X, m.Row2.Y, m.Row2.Z, m.Row2.W, m.Row3.X, m.Row3.Y, m.Row3.Z, m.Row3.W,
				state.TextureTranslation.Row3.X, state.TextureTranslation.Row3.Y
			};
			int blend = (int)state.DaytimeNighttimeBlend;
			int now = Environment.TickCount;
			// Resend every 2-4 s anyway, in case Unreal missed one; the offset spreads them out.
			var sentCache = bTFO ? SentTFO : SentDynamic;
			var staticParts = bTFO ? TFOStaticParts : OtherStaticParts;
			if (sentCache.TryGetValue(state, out SentScenery last) &&
				ReferenceEquals(last.Prototype, state.Prototype) && last.Blend == blend &&
				unchecked(now - last.Tick) < 2000 + instanceId % 20 * 100 &&
				(staticParts.Contains(state) || matrix.SequenceEqual(last.Matrix)))
			{
				return true;
			}
			sentCache[state] = new SentScenery { Prototype = state.Prototype, Matrix = matrix, Blend = blend, Tick = now };
			return false;
		}

		// A new generation is created for every successful IPC handshake.
			// Snapshot consumers use it to invalidate mesh IDs cached from an
		// earlier connection (including an OpenBVE process restart).
		private static string CurrentSessionId = Guid.NewGuid().ToString("N");

		private class TextureExportData
		{
			public Texture SourceTexture
			{
				get; set;
			}
			public string TextureId
			{
				get; set;
			}
			public int Width
			{
				get; set;
			}
			public int Height
			{
				get; set;
			}
			public string PixelFormat
			{
				get; set;
			}
			public string PixelsBase64
			{
				get; set;
			}

			public string TexturePath
			{
				get; set;
			}
			public bool IsPending
			{
				get; set;
			}			public int CurrentFrame
			{
				get; set;
			}
			public int TotalFrames
			{
				get; set;
			}
			public double FrameInterval
			{
				get; set;
			}
		}
		private const string PipeName = "OpenBVE.Simulation";

		private static Thread serverThread;
		private static volatile bool running;
		private static readonly object PipeLock = new object();
		private static NamedPipeServerStream currentPipe;


		[DataContract]
		private class IpcRequest
		{
			[DataMember(Name = "type")]
			public string Type
			{
				get; set;
			}

			[DataMember(Name = "command")]
			public string Command
			{
				get; set;
			}

			[DataMember(Name = "pressed")]
			public bool Pressed
			{
				get; set;
			}
			[DataMember(Name = "textureId")]
			public string TextureId
			{
				get; set;
			}
			[DataMember(Name = "includePixels")]
			public bool IncludePixels
			{
				get; set;
			}

		}
		[DataContract]
		private class CameraWorldState
		{
			[DataMember(Name = "x")]
			public double X
			{
				get; set;
			}

			[DataMember(Name = "y")]
			public double Y
			{
				get; set;
			}

			[DataMember(Name = "z")]
			public double Z
			{
				get; set;
			}

			[DataMember(Name = "directionX")]
			public double DirectionX
			{
				get; set;
			}

			[DataMember(Name = "directionY")]
			public double DirectionY
			{
				get; set;
			}

			[DataMember(Name = "directionZ")]
			public double DirectionZ
			{
				get; set;
			}

			[DataMember(Name = "upX")]
			public double UpX
			{
				get; set;
			}

			[DataMember(Name = "upY")]
			public double UpY
			{
				get; set;
			}

			[DataMember(Name = "upZ")]
			public double UpZ
			{
				get; set;
			}

			[DataMember(Name = "sideX")]
			public double SideX
			{
				get; set;
			}

			[DataMember(Name = "sideY")]
			public double SideY
			{
				get; set;
			}

			[DataMember(Name = "sideZ")]
			public double SideZ
			{
				get; set;
			}

			[DataMember(Name = "verticalViewingAngle")]
			public double VerticalViewingAngle
			{
				get; set;
			}

			[DataMember(Name = "horizontalViewingAngle")]
			public double HorizontalViewingAngle
			{
				get; set;
			}
			[DataMember(Name = "isInterior")]
			public bool IsInterior
			{
				get; set;
			}
		}

		[DataContract]
		private class StaticObjectSnapshot
		{
			/// <summary>Player train position, forward and up, read at the same instant as a train snapshot.</summary>
			/// <summary>Every live train instance, including static ones left out of instances.</summary>
			[DataMember(Name = "activeInstanceIds", EmitDefaultValue = false)]
			public List<int> ActiveInstanceIds { get; set; }

			/// <summary>Route lighting and background; sent with scenery snapshots only.</summary>
			[DataMember(Name = "environment", EmitDefaultValue = false)]
			public EnvironmentData Environment { get; set; }

			/// <summary>Route .Brightness at the camera, 0 to 1; train snapshots only.</summary>
			[DataMember(Name = "routeBrightness", EmitDefaultValue = true)]
			public double? RouteBrightness { get; set; }

			/// <summary>Red, green, blue, intensity at the camera; train snapshots only.</summary>
			[DataMember(Name = "cameraAmbient", EmitDefaultValue = false)]
			public double[] CameraAmbient { get; set; }

			[DataMember(Name = "carTransforms", EmitDefaultValue = false)]
			public double[] CarTransforms { get; set; }

			[DataMember(Name = "referenceTransform", EmitDefaultValue = false)]
			public double[] ReferenceTransform { get; set; }

			/// <summary>Camera pose, sent only when OpenBVE places the cab relative to the camera.</summary>
			[DataMember(Name = "referenceCamera", EmitDefaultValue = false)]
			public double[] ReferenceCamera { get; set; }

			[DataMember(Name = "type")]
		public string Type
		{
			get; set;
		}
			[DataMember(Name = "status")]
		public string Status
		{
			get; set;
		}
			[DataMember(Name = "meshDefinitions")]
		public List<StaticMeshData> MeshDefinitions
		{
			get; set;
		}
			/// <summary>Instances packed as binary records (base64) in place of the list.</summary>
			[DataMember(Name = "instanceData", EmitDefaultValue = false)]
			public string InstanceData { get; set; }

			[DataMember(Name = "instances")]
		public List<StaticObjectInstanceData> Instances
		{
			get; set;
		}

			[DataMember(Name = "lifecycleCreatedInstanceIds", EmitDefaultValue = false)]
			public List<int> LifecycleCreatedInstanceIds { get; set; }
			[DataMember(Name = "lifecycleUpdatedInstanceIds", EmitDefaultValue = false)]
			public List<int> LifecycleUpdatedInstanceIds { get; set; }
			[DataMember(Name = "lifecycleRemovedInstanceIds", EmitDefaultValue = false)]
			public List<int> LifecycleRemovedInstanceIds { get; set; }
			[DataMember(Name = "snapshotMode", EmitDefaultValue = false)]
			public string SnapshotMode { get; set; }
		}

		[DataContract]
		private class StaticMeshData
		{
			[DataMember(Name = "meshId")]
	public int MeshId
	{
		get; set;
	}
			// Sent in the binary section, not in the JSON.
	public List<double[]> Vertices
	{
		get; set;
	}
			// Sent in the binary section, not in the JSON.
	public List<StaticFaceData> Faces
	{
		get; set;
	}
			[DataMember(Name = "materials")]
	public List<StaticMaterialData> Materials
	{
		get; set;
	}
		}

 [DataContract]
       private class StaticFaceData
       {
	 [DataMember(Name = "materialIndex")] public int MaterialIndex
{
	get; set;
}
 [DataMember(Name = "flags")] public int Flags
{
	get; set;
}
 [DataMember(Name = "vertices")] public List<StaticFaceVertexData> Vertices
{
	get; set;
}
       }

 [DataContract]
       private class StaticFaceVertexData
       {
 [DataMember(Name = "index")] public int Index
{
	get; set;
}
 [DataMember(Name = "normal")] public double[] Normal
{
	get; set;
}
       }

 [DataContract]
       private class StaticMaterialData
       {
	 [DataMember(Name = "color")] public int[] Color
{
	get; set;
}
			[DataMember(Name = "emissiveColor")] public int[] EmissiveColor
			{
				get; set;
			}
			
			public int[] TransparentColor
			{
				get; set;
			}
			[DataMember(Name = "flags")] public int Flags
{
	get; set;
}
 [DataMember(Name = "blendMode")] public int BlendMode
{
	get; set;
}
 public bool HasDaytimeTexture
{
	get; set;
}
 public bool HasNighttimeTexture
{
	get; set;
}
 public bool HasLightMapTexture
{
	get; set;
}
			[DataMember(Name = "daytimeTextureId")]
			public string DaytimeTextureId
			{
				get; set;
			}

			[DataMember(Name = "nighttimeTextureId")]
			public string NighttimeTextureId
			{
				get; set;
			}

			[DataMember(Name = "lightMapTextureId")]
			public string LightMapTextureId
			{
				get; set;
			}
		}

 [DataContract]
       private class StaticObjectInstanceData
       {
			[DataMember(Name = "carIndex", EmitDefaultValue = true)]
			public int CarIndex { get; set; }

			/// <summary>UV offset from TextureShiftX/YFunction; absent when zero.</summary>
			[DataMember(Name = "textureOffset", EmitDefaultValue = false)]
			public double[] TextureOffset { get; set; }

	 [DataMember(Name = "instanceId")] public int InstanceId
{
	get; set;
}
 [DataMember(Name = "meshId")] public int MeshId
{
	get; set;
}
 [DataMember(Name = "worldPosition")] public double[] WorldPosition
{
	get; set;
}
 [DataMember(Name = "modelMatrix")] public double[] ModelMatrix
{
	get; set;
}
 [DataMember(Name = "animatedRotationMatrix", EmitDefaultValue = false)] public double[] AnimatedRotationMatrix
{
	get; set;
}
 [DataMember(Name = "animatedRotationXMatrix", EmitDefaultValue = false)] public double[] AnimatedRotationXMatrix
{
	get; set;
}
 public double[] AnimatedRotationYMatrix
{
	get; set;
}
 public double[] AnimatedRotationZMatrix
{
	get; set;
}
 [DataMember(Name = "animatedRotationXDirection", EmitDefaultValue = false)] public double[] AnimatedRotationXDirection
{
	get; set;
}
 public double StartingDistance
{
	get; set;
}
 public double EndingDistance
{
	get; set;
}
 [DataMember(Name = "daytimeNighttimeBlend")] public int DaytimeNighttimeBlend
{
	get; set;
}
 public bool DisableShadowCasting
{
	get; set;
}
			[DataMember(Name = "isInterior")]
			public bool IsInterior
			{
				get; set;
			}

		}

		[DataContract]
		private class IpcResponse
		{
			[DataMember(Name = "sampleTime", EmitDefaultValue = false)]
			public double SampleTime { get; set; }

			[DataMember(Name = "carTransforms", EmitDefaultValue = false)]
			public double[] OtherCarTransforms { get; set; }


			[DataMember(Name = "headlights")]
			public List<TrainManager.HeadlightWorldState> Headlights
			{
				get; set;
			}
			[DataMember(Name = "type")]
			public string Type
			{
				get; set;
			}

			[DataMember(Name = "status")]
			public string Status
			{
				get; set;
			}

			[DataMember(Name = "message")]
			public string Message
			{
				get; set;
			}

			[DataMember(Name = "sessionId")]
			public string SessionId
			{
				get; set;
			}

			[DataMember(Name = "speed")]
			public double Speed
			{
				get; set;
			}

			[DataMember(Name = "powerNotch")]
			public int PowerNotch
			{
				get; set;
			}

			[DataMember(Name = "brakeNotch")]
			public int BrakeNotch
			{
				get; set;
			}

			[DataMember(Name = "powerMaximum")]
			public int PowerMaximum
			{
				get; set;
			}

			[DataMember(Name = "brakeMaximum")]
			public int BrakeMaximum
			{
				get; set;
			}

			[DataMember(Name = "emergencyBrake")]
			public bool EmergencyBrake
			{
				get; set;
			}

			[DataMember(Name = "carCount")]
			public int CarCount
			{
				get; set;
			}

			[DataMember(Name = "reverserPosition")]
			public int ReverserPosition
			{
				get; set;
			}

			[DataMember(Name = "trainLength")]
			public double TrainLength
			{
				get; set;
			}

			[DataMember(Name = "speedKmh")]
			public double SpeedKmh
			{
				get; set;
			}

			[DataMember(Name = "trackPositionMeters")]
			public double trackPositionMeters
			{
				get; set;
			}
			[DataMember(Name = "trackIndex")]
			public int TrackIndex
			{
				get; set;
			}

			[DataMember(Name = "worldX")]
			public double WorldX
			{
				get; set;
			}

			[DataMember(Name = "worldY")]
			public double WorldY
			{
				get; set;
			}

			[DataMember(Name = "worldZ")]
			public double WorldZ
			{
				get; set;
			}

			[DataMember(Name = "directionX")]
			public double DirectionX
			{
				get; set;
			}

			[DataMember(Name = "directionY")]
			public double DirectionY
			{
				get; set;
			}

			[DataMember(Name = "directionZ")]
			public double DirectionZ
			{
				get; set;
			}

			[DataMember(Name = "upX")]
			public double UpX
			{
				get; set;
			}

			[DataMember(Name = "upY")]
			public double UpY
			{
				get; set;
			}

			[DataMember(Name = "upZ")]
			public double UpZ
			{
				get; set;
			}

			[DataMember(Name = "cars")]
			public List<CarWorldState> Cars
			{
				get; set;
			}
			[DataMember(Name = "camera")]
			public CameraWorldState Camera
			{
				get; set;
			}
			[DataMember(Name = "staticObjects")]
			public StaticObjectSnapshot StaticObjects
			{
				get; set;
			}

			[DataMember(Name = "trainObjects")]
			public StaticObjectSnapshot TrainObjects
			{
				get; set;
			}

			[DataMember(Name = "dynamicObjects")]
			public StaticObjectSnapshot DynamicObjects
			{
				get; set;
			}
			[DataMember(Name = "textureId")]
			public string TextureId
			{
				get; set;
			}

			[DataMember(Name = "width")]
			public int Width
			{
				get; set;
			}

			[DataMember(Name = "height")]
			public int Height
			{
				get; set;
			}

			[DataMember(Name = "pixelFormat")]
			public string PixelFormat
			{
				get; set;
			}

			[DataMember(Name = "pixels")]
			public string Pixels
			{				get; set;
			}

			[DataMember(Name = "texturePath")]
			public string TexturePath
			{
				get; set;
			}

			[DataMember(Name = "currentFrame")]
			public int CurrentFrame
			{
				get; set;
			}

			[DataMember(Name = "totalFrames")]
			public int TotalFrames
			{
				get; set;
			}

			[DataMember(Name = "frameInterval")]
			public double FrameInterval
			{
				get; set;
			}
		
		}

		public static void Start()
		{
			if (running)
			{
				return;
			}

			running = true;

			serverThread = new Thread(ServerLoop);
			serverThread.IsBackground = true;
			serverThread.Name = "OpenBVE IPC Server";
			serverThread.Start();

			// State and scenery animation have their own pipes, so neither waits behind the others.
			StartChannel(".State", "getTrainState");
			StartChannel(".Dynamic", "getDynamicObjectSnapshot");
			StartChannel(".Train", "getTrainObjectSnapshot");
			StartChannel(".Cab", "getCabObjectSnapshot");
			StartChannel(".TFO", "getTFOObjectSnapshot");
			StartChannel(".Others", "getOtherTrainStates");
		}

		public static void Stop()
		{
			running = false;

			lock (PipeLock)
			{
				if (currentPipe != null)
				{
					currentPipe.Dispose();
					currentPipe = null;
				}
			}

			if (serverThread != null && serverThread.IsAlive)
			{
				serverThread.Join(1000);
			}
		}

		private sealed class MainThreadJob
		{
			public IpcRequest Request;
			public IpcResponse Response;
			public long Sequence;
			public long EnqueuedTimestamp;
			public int QueueDepthAtEnqueue;
			public volatile bool Abandoned;
			public readonly ManualResetEventSlim Done = new ManualResetEventSlim(false);
		}

		private static readonly System.Collections.Concurrent.ConcurrentQueue<MainThreadJob> MainThreadJobs =
			new System.Collections.Concurrent.ConcurrentQueue<MainThreadJob>();
		private static long MainThreadJobSequence;

		/// <summary>Runs queued IPC reads. Call only from the game thread, between object updates.</summary>
		public static void ProcessMainThreadJobs()
		{
			MainThreadJob job;
			while (MainThreadJobs.TryDequeue(out job))
			{
				long startedTimestamp = System.Diagnostics.Stopwatch.GetTimestamp();
				double queueWaitMs = (startedTimestamp - job.EnqueuedTimestamp) *
					1000.0 / System.Diagnostics.Stopwatch.Frequency;
				if (job.Abandoned)
				{
					if (job.Request != null && job.Request.Type == "getTFOObjectSnapshot")
					{
						LogTFOIpc("Main-thread job abandoned | Seq=" + job.Sequence +
							" | QueueWaitMs=" + queueWaitMs.ToString("F1") +
							" | QueueDepthAtEnqueue=" + job.QueueDepthAtEnqueue +
							" | QueueDepthAtDequeue=" + MainThreadJobs.Count);
					}
					continue;
				}

				long handlerAllocatedBefore = GC.GetAllocatedBytesForCurrentThread();
				var handlerTimer = System.Diagnostics.Stopwatch.StartNew();
				try
				{
					job.Response = HandleRequest(job.Request);
				}
				catch (Exception ex)
				{
					if (job.Request != null && job.Request.Type == "getTFOObjectSnapshot")
					{
						LogTFOIpc("Snapshot handler exception | " + ex);
					}
					job.Response = new IpcResponse { Type = "error", Status = "error", Message = ex.Message };
				}
				finally
				{
					handlerTimer.Stop();
					long handlerAllocatedBytes = GC.GetAllocatedBytesForCurrentThread() - handlerAllocatedBefore;
					if (job.Request != null && (job.Request.Type == "getTFOObjectSnapshot" ||
						handlerTimer.Elapsed.TotalMilliseconds >= 50.0 || queueWaitMs >= 50.0))
					{
						LogTFOIpc("Main-thread job timing | Type=" + job.Request.Type +
							" | Seq=" + job.Sequence +
							" | QueueWaitMs=" + queueWaitMs.ToString("F1") +
							" | HandlerMs=" + handlerTimer.Elapsed.TotalMilliseconds.ToString("F1") +
							" | HandlerAllocatedKB=" + (handlerAllocatedBytes / 1024.0).ToString("F1") +
							" | QueueDepthAtEnqueue=" + job.QueueDepthAtEnqueue +
							" | QueueDepthAtDequeue=" + MainThreadJobs.Count);
					}
					job.Done.Set();
				}
			}
		}

		private static IpcResponse Dispatch(IpcRequest request)
		{
			// Only these touch live renderer objects and textures.
			bool needsGameThread = request != null && request.Type != null &&
				(request.Type.EndsWith("ObjectSnapshot", StringComparison.Ordinal) ||
				 request.Type == "getStaticObjectStateUpdates" ||
				 request.Type == "getTexture" || request.Type == "ping");

			if (!needsGameThread)
			{
				return HandleRequest(request);
			}

			MainThreadJob job = new MainThreadJob
			{
				Request = request,
				Sequence = Interlocked.Increment(ref MainThreadJobSequence),
				EnqueuedTimestamp = System.Diagnostics.Stopwatch.GetTimestamp()
			};
			MainThreadJobs.Enqueue(job);
			job.QueueDepthAtEnqueue = MainThreadJobs.Count;

			if (!job.Done.Wait(10000))
			{
				job.Abandoned = true;
				return new IpcResponse { Type = "error", Status = "error", Message = "Game thread did not respond." };
			}

			return job.Response;
		}

		private static volatile bool resetDynamicChannel;
		private static volatile bool resetTrainChannel;
		private static volatile bool resetCabChannel;
		private static volatile bool resetTFOChannel;
		// Parts of other trains that move only with their car.
		private static readonly HashSet<ObjectState> OtherStaticParts = new HashSet<ObjectState>();
		private static readonly Dictionary<ObjectState, KeyValuePair<int, int>> SentStatic =
			new Dictionary<ObjectState, KeyValuePair<int, int>>();
		private static readonly HashSet<ObjectState> LiveStatic = new HashSet<ObjectState>();
		private static readonly Dictionary<ObjectState, int> TrainObjectCar = new Dictionary<ObjectState, int>();
		private static readonly Dictionary<ObjectState, int> TFOObjectCar = new Dictionary<ObjectState, int>();
		private static readonly HashSet<ObjectState> TFOStaticParts = new HashSet<ObjectState>();

		private static void StartChannel(string suffix, string requestType)
		{
			Thread thread = new Thread(() => ChannelLoop(suffix, requestType));
			thread.IsBackground = true;
			thread.Name = "OpenBVE IPC " + suffix;
			thread.Start();
		}

		private static void ChannelLoop(string suffix, string requestType)
		{
			while (running)
			{
				try
				{
					using (var pipe = new NamedPipeServerStream(PipeName + suffix, PipeDirection.InOut, 1,
						PipeTransmissionMode.Byte, PipeOptions.None, 1 << 20, 1 << 20))
					{
						pipe.WaitForConnection();
						if (suffix == ".Dynamic")
						{
							// The game thread forgets what it sent before building the next snapshot.
							resetDynamicChannel = true;
						}
						else if (suffix == ".Train")
						{
							resetTrainChannel = true;
						}
						else if (suffix == ".Cab")
						{
							resetCabChannel = true;
						}
						else if (suffix == ".TFO")
						{
							resetTFOChannel = true;
						}
						using (var reader = new StreamReader(pipe, Encoding.UTF8, false, 1024, true))
						using (var writer = new StreamWriter(pipe, new UTF8Encoding(false), 65536, true))
						{
							writer.AutoFlush = true;
							string line;
							while (running && (line = reader.ReadLine()) != null)
							{
								var requestTimer = suffix == ".TFO" ? System.Diagnostics.Stopwatch.StartNew() : null;
								IpcRequest request = Deserialize<IpcRequest>(line);
								IpcResponse response = request != null && request.Type == requestType
									? Dispatch(request)
									: new IpcResponse { Type = "error", Status = "error", Message = "This pipe only accepts " + requestType + "." };
								if (suffix == ".TFO")
								{
									int instances = response?.DynamicObjects?.Instances == null ? -1 : response.DynamicObjects.Instances.Count;
									int meshes = response?.DynamicObjects?.MeshDefinitions == null ? -1 : response.DynamicObjects.MeshDefinitions.Count;
									LogTFOIpc("Channel response | Type=" + (response?.Type ?? "null") +
										" | Status=" + (response?.Status ?? "null") +
										" | Message=" + (response?.Message ?? "") +
										" | Instances=" + instances + " | Meshes=" + meshes +
										" | HandleMs=" + requestTimer.Elapsed.TotalMilliseconds.ToString("F1"));
								}
								PackInstances(response);
									WriteFrame(pipe, Serialize(response), response);
							}
						}
					}
				}
				catch (Exception ex)
				{
					// The client went away; wait for the next one. Keep TFO failures in a
					// file because Debug output is not normally visible in packaged runs.
					System.Diagnostics.Debug.WriteLine("[IPC " + suffix + "] " + ex);
					if (suffix == ".TFO")
					{
						LogTFOIpc("Channel exception | " + ex);
					}
					Thread.Sleep(100);
				}
			}
		}

		private static void ServerLoop()
		{
			while (running)
			{
				NamedPipeServerStream pipe = null;

				try
				{
					pipe = new NamedPipeServerStream(
						PipeName,
						PipeDirection.InOut,
						1,
						PipeTransmissionMode.Byte,
						PipeOptions.None,
						1 << 20,
						1 << 20);

					lock (PipeLock)
					{
						currentPipe = pipe;
					}

					pipe.WaitForConnection();

					if (!running)
					{
						break;
					}

					// A new host connection has no cached meshes yet.
					SentMeshIds.Clear();

					SentStaticMeshDefinitionTicks.Clear();
					SentTrainMeshIds.Clear();
					SentStaticCab.Clear();
					SentDynamic.Clear();
					SentStatic.Clear();
					SentDynamicMeshDefinitionTicks.Clear();

					using (StreamReader reader =
						new StreamReader(pipe, Encoding.UTF8, false, 1024, true))
					using (StreamWriter writer =
						new StreamWriter(pipe, new UTF8Encoding(false), 65536, true))
					{
						writer.AutoFlush = true;

						string line;

						while (running && pipe.IsConnected &&
							   (line = reader.ReadLine()) != null)
						{
							long requestAllocatedBefore = GC.GetAllocatedBytesForCurrentThread();
							System.Diagnostics.Stopwatch deserializeTimer =
	System.Diagnostics.Stopwatch.StartNew();

							IpcRequest request = Deserialize<IpcRequest>(line);

							double deserializeMs = deserializeTimer.Elapsed.TotalMilliseconds;

							bool measureSnapshot =
								request != null &&
								(request.Type == "getStaticObjectSnapshot" ||
								 request.Type == "getStaticObjectStateUpdates" ||
								 request.Type == "getTrainObjectSnapshot" ||
								 request.Type == "getDynamicObjectSnapshot" ||
								 request.Type == "getCabObjectSnapshot" ||
								 request.Type == "getTFOObjectSnapshot");

							System.Diagnostics.Stopwatch handleTimer =
								System.Diagnostics.Stopwatch.StartNew();

							IpcResponse response = Dispatch(request);

							double handleMs = handleTimer.Elapsed.TotalMilliseconds;

							var packTimer = System.Diagnostics.Stopwatch.StartNew();
							PackInstances(response);
							packTimer.Stop();
							double packMs = packTimer.Elapsed.TotalMilliseconds;

							var serializeTimer = System.Diagnostics.Stopwatch.StartNew();
							byte[] responseJson = Serialize(response);
							serializeTimer.Stop();
							double serializeMs = serializeTimer.Elapsed.TotalMilliseconds;

							System.Diagnostics.Stopwatch writeTimer =
								System.Diagnostics.Stopwatch.StartNew();
							double meshBuildMs;
							int meshBytes;
							WriteFrame(pipe, responseJson, response, out meshBuildMs, out meshBytes);
							double writeMs = writeTimer.Elapsed.TotalMilliseconds;
							long requestAllocatedBytes = GC.GetAllocatedBytesForCurrentThread() - requestAllocatedBefore;

							if (measureSnapshot)
							{
								int staticInstances = response?.StaticObjects?.Instances?.Count ?? 0;
								int trainInstances = response?.TrainObjects?.Instances?.Count ?? 0;
								int dynamicInstances = response?.DynamicObjects?.Instances?.Count ?? 0;
								int meshDefinitions = (response?.StaticObjects?.MeshDefinitions?.Count ?? 0) +
									(response?.TrainObjects?.MeshDefinitions?.Count ?? 0) +
									(response?.DynamicObjects?.MeshDefinitions?.Count ?? 0);
								Console.WriteLine(
									"[IPC PERF] {0} | DeserializeMs={1:F1} | HandleDispatchMs={2:F1} | " +
									"PackMs={3:F1} | SerializeMs={4:F1} | MeshBuildMs={5:F1} | " +
									"WriteMs={6:F1} | JSONBytes={7} | MeshBytes={8} | " +
									"StaticInstances={9} | TrainInstances={10} | DynamicInstances={11} | " +
									"MeshDefinitions={12} | WorkerAllocatedKB={13:F1}",
									request.Type, deserializeMs, handleMs, packMs, serializeMs,
									meshBuildMs, writeMs, responseJson.Length, meshBytes,
									staticInstances, trainInstances, dynamicInstances, meshDefinitions,
									requestAllocatedBytes / 1024.0);
							}
						}
					}
				}
				catch (IOException)
				{
					// A client disconnected or the server is shutting down.
				}
				catch (ObjectDisposedException)
				{
					// Expected when Stop() interrupts a pending connection.
				}
				catch (Exception ex)
				{
					File.AppendAllText(
						Path.Combine(Path.GetTempPath(), "OpenBVE_IpcError.log"),
						DateTime.Now.ToString("HH:mm:ss.fff") + " " + ex + Environment.NewLine);
				}
				finally
				{
					lock (PipeLock)
					{
						if (ReferenceEquals(currentPipe, pipe))
						{
							currentPipe = null;
						}
					}

					if (pipe != null)
					{
						pipe.Dispose();
					}
				}
			}
		}



		private static IpcResponse HandleRequest(IpcRequest request)
		{
			if (request == null || string.IsNullOrEmpty(request.Type))
			{
				return new IpcResponse
				{
					Type = "error",
					Status = "error",
					Message = "Invalid request"
				};
			}


			if (request.Type == "ping")
			{
				// Each IPC connection starts a fresh, explicitly identified
				// snapshot generation. Unreal will discard definitions from the
				// previous generation before importing this connection's snapshot.
				CurrentSessionId = Guid.NewGuid().ToString("N");
				ResetMeshRegistry();
				ResetTextureRegistry();
				return new IpcResponse
				{
					Type = "pong",
					Status = "ok",
					SessionId = CurrentSessionId,
					Message = "OpenBVE IPC server is running"
				};
			}

			if (request.Type == "getTrainState")
			{
				TrainManager.PlayerTrainState state;
				CameraWorldState cameraState;

				lock (StateLock)
				{
					state = latestTrainState;
					cameraState = latestCameraState;
				}

				if (state == null)
				{
					return new IpcResponse
					{
						Type = "trainState",
						Status = "unavailable",
						Message = "No player train is currently available"
					};
				}

				return new IpcResponse
				{
					Type = "trainState",
					Status = "ok",
					Speed = state.Speed,
					PowerNotch = state.PowerNotch,
					BrakeNotch = state.BrakeNotch,
					PowerMaximum = state.PowerMaximum,
					BrakeMaximum = state.BrakeMaximum,
					EmergencyBrake = state.EmergencyBrake,
					CarCount = state.CarCount,
					ReverserPosition = state.ReverserPosition,
					SpeedKmh = state.SpeedKmh,
					TrainLength = state.TrainLength,
					trackPositionMeters = state.TrackPositionMeters,
					TrackIndex = state.TrackIndex,
					WorldX = state.WorldX,
					WorldY = state.WorldY,
					WorldZ = state.WorldZ,
					DirectionX = state.DirectionX,
					DirectionY = state.DirectionY,
					DirectionZ = state.DirectionZ,
					UpX = state.UpX,
					UpY = state.UpY,
					UpZ = state.UpZ,
					Cars = state.Cars ?? new List<CarWorldState>(),
					Camera = cameraState,
					Headlights = state.Headlights ??
	new List<TrainManager.HeadlightWorldState>(),
				};
			}

			if (request.Type == "getStaticObjectStateUpdates")
			{
				if (Program.Renderer == null)
					return new IpcResponse { Type = "staticObjectDelta", Status = "unavailable", SessionId = CurrentSessionId };
				var visibleStates = Program.Renderer.StaticObjectStates.Where(state => state != null && Program.Renderer.VisibleObjects.Objects.ContainsKey(state)).ToList();
				var visibleSet = new HashSet<ObjectState>(visibleStates);
				var changedStates = new List<ObjectState>();
				foreach (ObjectState state in visibleStates)
				{
					bool hasId = StaticInstanceIds.TryGetValue(state, out int id);
					bool changed = !hasId || !StaticLifecycle.TryGetValue(state, out StaticLifecycleState previous) || StaticLifecycleChanged(state, previous);
					bool resend = !SentStatic.TryGetValue(state, out var sent) ||
						sent.Key != (int)state.DaytimeNighttimeBlend ||
						unchecked(Environment.TickCount - sent.Value) >= 10000 + (hasId ? id : 0) % 50 * 100;
					if (changed || resend)
						changedStates.Add(state);
				}
				foreach (ObjectState state in changedStates) SentStatic.Remove(state);
				// New objects first, so periodic resends cannot use up the build time before them.
				changedStates = changedStates.OrderBy(state => StaticLifecycle.ContainsKey(state)).ToList();
				StaticObjectSnapshot delta = BuildObjectSnapshot(changedStates, true, null, StaticInstanceIds, StaticUpdateBuildBudgetMilliseconds);
				delta.Type = "staticObjectDelta";
				delta.SnapshotMode = "delta";
				delta.Environment = BuildEnvironment();
				foreach (ObjectState gone in StaticLifecycle.Keys.Where(state => !visibleSet.Contains(state)).ToList())
				{
					if (delta.LifecycleRemovedInstanceIds == null) delta.LifecycleRemovedInstanceIds = new List<int>();
					if (StaticInstanceIds.TryGetValue(gone, out int goneId)) delta.LifecycleRemovedInstanceIds.Add(goneId);
					StaticLifecycle.Remove(gone);
					SentStatic.Remove(gone);
				}
				return new IpcResponse { Type = "staticObjectDelta", Status = "ok", SessionId = CurrentSessionId, StaticObjects = delta };
			}

			if (request.Type == "getStaticObjectSnapshot")
			{
				LiveStatic.Clear();
				StaticObjectSnapshot scenery = Program.Renderer == null
					? null
					: BuildObjectSnapshot(
						Program.Renderer.StaticObjectStates,
						true,
						null,
						StaticInstanceIds);
				if (scenery != null)
				{
					scenery.Environment = BuildEnvironment();
				}

				// Emit lifecycle removals while retaining stable IDs for returning objects.
				foreach (ObjectState gone in StaticLifecycle.Keys.Where(state => !LiveStatic.Contains(state)).ToList())
				{
					if (scenery != null)
					{
						if (scenery.LifecycleRemovedInstanceIds == null)
							scenery.LifecycleRemovedInstanceIds = new List<int>();
						if (StaticInstanceIds.TryGetValue(gone, out int goneId))
							scenery.LifecycleRemovedInstanceIds.Add(goneId);
					}
					StaticLifecycle.Remove(gone);
				}

				// Forget objects that have gone, so they are sent again if they return.
				foreach (var gone in new List<ObjectState>(SentStatic.Keys))
				{
					if (!LiveStatic.Contains(gone))
					{
						SentStatic.Remove(gone);
					}
				}

				return new IpcResponse
				{
					Type = "staticObjectSnapshot",
					Status = Program.Renderer == null ? "unavailable" : "ok",
					SessionId = CurrentSessionId,
					StaticObjects = scenery
				};
			}

			if (request.Type == "getOtherTrainStates")
			{
				lock (StateLock)
				{
					return new IpcResponse
					{
						Type = "otherTrainStates",
						Status = "ok",
						SessionId = CurrentSessionId,
						SampleTime = latestOtherTime,
						OtherCarTransforms = latestOtherCars
					};
				}
			}

			if (request.Type == "getDynamicObjectSnapshot")
			{
				if (Program.Renderer == null)
				{
					return new IpcResponse
					{
						Type = "dynamicObjectSnapshot",
						Status = "unavailable",
						SessionId = CurrentSessionId
					};
				}

				// Animated train elements are already exported by getTrainObjectSnapshot.
				HashSet<ObjectState> unusedInterior;
				HashSet<ObjectState> activeTrainObjects =
					new HashSet<ObjectState>(GetActiveTrainObjects(out unusedInterior));

				List<ObjectState> visibleDynamicObjects =
					Program.Renderer.DynamicObjectStates
						.Where(state => state != null &&
							state.Prototype != null &&
							state.Prototype.Mesh != null &&
							!activeTrainObjects.Contains(state) &&
							Program.Renderer.VisibleObjects.Objects.ContainsKey(state))
						.ToList();

				// In the cab view, nothing else belonging to our own train is scenery.
				// Unreal does not hide scenery, so these would flash up outside the cab.
				var cameraMode = Program.Renderer.Camera.CurrentMode;
				if (cameraMode == OpenBveApi.Runtime.CameraViewMode.Interior ||
					cameraMode == OpenBveApi.Runtime.CameraViewMode.InteriorLookAhead)
				{
					HashSet<ObjectState> ownTrain = GetAllPlayerTrainObjects();
					visibleDynamicObjects.RemoveAll(ownTrain.Contains);
				}

				if (resetDynamicChannel)
				{
					resetDynamicChannel = false;
					SentDynamic.Clear();
					SentStatic.Clear();
					SentDynamicMeshDefinitionTicks.Clear();
				}

				// Refresh car ownership and static/animated classification for AI trains and TFOs.
				RefreshOtherTrainObjectMaps(visibleDynamicObjects);
				visibleDynamicObjects.RemoveAll(state => TFOObjectCar.ContainsKey(state));

				// Forget parts that left view, so they are sent again when they return.
				var visible = new HashSet<ObjectState>(visibleDynamicObjects);
				foreach (var gone in new List<ObjectState>(SentDynamic.Keys))
				{
					if (!visible.Contains(gone))
					{
						SentDynamic.Remove(gone);
					}
				}

				StaticObjectSnapshot dynamicSnapshot = BuildObjectSnapshot(
						visibleDynamicObjects,
						false,
						null,
						DynamicInstanceIds);
				lock (StateLock)
				{
					// The sample taken when these objects were last placed.
					dynamicSnapshot.CarTransforms = latestOtherCars;
				}

				return new IpcResponse
				{
					Type = "dynamicObjectSnapshot",
					Status = "ok",
					SessionId = CurrentSessionId,
					DynamicObjects = dynamicSnapshot
				};
			}

			if (request.Type == "getTFOObjectSnapshot")
			{
				if (Program.Renderer == null)
				{
					LogTFOIpc("Snapshot unavailable | Renderer=null");
					return new IpcResponse { Type = "tfoObjectSnapshot", Status = "unavailable", Message = "Renderer is not initialized.", SessionId = CurrentSessionId };
				}
				var tfoRequestClock = System.Diagnostics.Stopwatch.StartNew();
				var manager = Program.TrainManager;
				int tfoTrainCount = manager == null ? 0 : manager.TFOs.OfType<TrainBase>().Count();
				var tfoPhaseClock = System.Diagnostics.Stopwatch.StartNew();
				RefreshOtherTrainObjectMaps();
				double mapRefreshMs = tfoPhaseClock.Elapsed.TotalMilliseconds;
				tfoPhaseClock.Restart();
				if (resetTFOChannel)
				{
					resetTFOChannel = false;
					TFOInstanceIds.Clear();
					NextTFOInstanceId = 3000000;
					SentTFO.Clear();
					SentTFOMeshDefinitionTicks.Clear();
				}
				var visibleTFOObjects = TFOObjectCar.Keys
					.Where(state => state != null && state.Prototype != null && state.Prototype.Mesh != null && Program.Renderer.VisibleObjects.Objects.ContainsKey(state))
					.ToList();
				double visibilityMs = tfoPhaseClock.Elapsed.TotalMilliseconds;
				tfoPhaseClock.Restart();
				var liveTFO = new HashSet<ObjectState>(visibleTFOObjects);
				foreach (var gone in new List<ObjectState>(SentTFO.Keys))
					if (!liveTFO.Contains(gone)) SentTFO.Remove(gone);
				double cleanupMs = tfoPhaseClock.Elapsed.TotalMilliseconds;
				tfoPhaseClock.Restart();
				StaticObjectSnapshot tfoSnapshot = BuildObjectSnapshot(visibleTFOObjects, false, null, TFOInstanceIds);
				double buildMs = tfoPhaseClock.Elapsed.TotalMilliseconds;
				tfoPhaseClock.Restart();
				lock (StateLock) { tfoSnapshot.CarTransforms = latestOtherCars; }
				double stateLockMs = tfoPhaseClock.Elapsed.TotalMilliseconds;
				double totalMs = tfoRequestClock.Elapsed.TotalMilliseconds;
				LogTFOIpc("Snapshot built | TFOTrains=" + tfoTrainCount +
					" | MappedObjects=" + TFOObjectCar.Count +
					" | VisibleObjects=" + visibleTFOObjects.Count +
					" | Instances=" + (tfoSnapshot.Instances == null ? -1 : tfoSnapshot.Instances.Count) +
					" | Meshes=" + (tfoSnapshot.MeshDefinitions == null ? -1 : tfoSnapshot.MeshDefinitions.Count) +
					" | CarTransformValues=" + (tfoSnapshot.CarTransforms == null ? -1 : tfoSnapshot.CarTransforms.Length));
				if (totalMs >= 100.0)
				{
					LogTFOIpc("Slow TFO snapshot phases | TotalMs=" + totalMs.ToString("F1") +
						" | MapRefreshMs=" + mapRefreshMs.ToString("F1") +
						" | VisibilityMs=" + visibilityMs.ToString("F1") +
						" | CleanupMs=" + cleanupMs.ToString("F1") +
						" | BuildMs=" + buildMs.ToString("F1") +
						" | StateLockMs=" + stateLockMs.ToString("F1") +
						" | VisibleObjects=" + visibleTFOObjects.Count +
						" | Instances=" + (tfoSnapshot.Instances == null ? -1 : tfoSnapshot.Instances.Count) +
						" | Meshes=" + (tfoSnapshot.MeshDefinitions == null ? -1 : tfoSnapshot.MeshDefinitions.Count));
				}
				return new IpcResponse { Type = "tfoObjectSnapshot", Status = "ok", SessionId = CurrentSessionId, DynamicObjects = tfoSnapshot };
			}

			if (request.Type == "getTrainObjectSnapshot")
			{
				HashSet<ObjectState> interiorObjects;

				List<ObjectState> objects =
					GetActiveTrainObjects(out interiorObjects);

				double? routeBrightness = CurrentRouteBrightness();

				if (resetTrainChannel)
				{
					resetTrainChannel = false;
					SentStaticCab.Clear();
					SentTrainMeshIds.Clear();
				}

				objects.RemoveAll(state => interiorObjects.Contains(state) && !StaticCabObjects.Contains(state));
				StaticObjectSnapshot snapshot = BuildObjectSnapshot(objects, false, interiorObjects, TrainInstanceIds);
				snapshot.RouteBrightness = routeBrightness;
				snapshot.CameraAmbient = CurrentAmbientLight();

				// Forget parts that have gone (e.g. a view change), so they are sent again on return.
				var live = new HashSet<ObjectState>(objects);
				foreach (var gone in new List<ObjectState>(SentStaticCab.Keys))
				{
					if (!live.Contains(gone))
					{
						SentStaticCab.Remove(gone);
					}
				}

				// Same test as AnimatedObject.Update uses to place the cab from the camera.
				var camera = Program.Renderer?.Camera;
				if (camera != null &&
					camera.CurrentRestriction != OpenBveApi.Graphics.CameraRestrictionMode.NotAvailable &&
					camera.CurrentRestriction != OpenBveApi.Graphics.CameraRestrictionMode.Restricted3D &&
					(camera.CurrentMode == OpenBveApi.Runtime.CameraViewMode.Interior ||
					 camera.CurrentMode == OpenBveApi.Runtime.CameraViewMode.InteriorLookAhead))
				{
					snapshot.ReferenceCamera = new double[]
					{
						camera.AbsolutePosition.X, camera.AbsolutePosition.Y, camera.AbsolutePosition.Z,
						camera.AbsoluteDirection.X, camera.AbsoluteDirection.Y, camera.AbsoluteDirection.Z,
						camera.AbsoluteUp.X, camera.AbsoluteUp.Y, camera.AbsoluteUp.Z
					};
				}

				// The state captured when these objects were placed; the train may have moved since.
				TrainManager.PlayerTrainState reference;
				lock (StateLock)
				{
					reference = latestTrainState;
				}
				if (reference != null && reference.Cars != null)
				{
					// Ten numbers per car: index, position, forward, up.
					var cars = new List<double>();
					foreach (var c in reference.Cars)
					{
						cars.AddRange(new double[]
						{
							c.Index, c.WorldX, c.WorldY, c.WorldZ,
							c.DirectionX, c.DirectionY, c.DirectionZ, c.UpX, c.UpY, c.UpZ
						});
					}
					snapshot.CarTransforms = cars.ToArray();
				}
				if (reference != null)
				{
					snapshot.ReferenceTransform = new double[]
					{
						reference.WorldX, reference.WorldY, reference.WorldZ,
						reference.DirectionX, reference.DirectionY, reference.DirectionZ,
						reference.UpX, reference.UpY, reference.UpZ
					};
				}

				return new IpcResponse
				{
					Type = "trainObjectSnapshot",
					Status = "ok",
					SessionId = CurrentSessionId,
					TrainObjects = snapshot
				};
			}

			if (request.Type == "getCabObjectSnapshot")
			{
				HashSet<ObjectState> interiorObjects;
				List<ObjectState> objects = GetActiveTrainObjects(out interiorObjects);
				objects.RemoveAll(state => !interiorObjects.Contains(state) || StaticCabObjects.Contains(state));
				if (resetCabChannel)
				{
					resetCabChannel = false;
					CabInstanceIds.Clear();
					NextCabInstanceId = 2000000;
					SentTrainMeshIds.Clear();
				}
				var camera = Program.Renderer?.Camera;
				bool interiorView = camera != null &&
					(camera.CurrentMode == OpenBveApi.Runtime.CameraViewMode.Interior || camera.CurrentMode == OpenBveApi.Runtime.CameraViewMode.InteriorLookAhead);
				if (!interiorView) objects.Clear();
				StaticObjectSnapshot snapshot = BuildObjectSnapshot(objects, false, interiorObjects, CabInstanceIds);
				snapshot.RouteBrightness = CurrentRouteBrightness();
				snapshot.CameraAmbient = CurrentAmbientLight();
				if (interiorView && camera.CurrentRestriction != OpenBveApi.Graphics.CameraRestrictionMode.NotAvailable && camera.CurrentRestriction != OpenBveApi.Graphics.CameraRestrictionMode.Restricted3D)
					snapshot.ReferenceCamera = new double[] { camera.AbsolutePosition.X, camera.AbsolutePosition.Y, camera.AbsolutePosition.Z, camera.AbsoluteDirection.X, camera.AbsoluteDirection.Y, camera.AbsoluteDirection.Z, camera.AbsoluteUp.X, camera.AbsoluteUp.Y, camera.AbsoluteUp.Z };
				TrainManager.PlayerTrainState reference;
				lock (StateLock) { reference = latestTrainState; }
				if (reference != null && reference.Cars != null)
				{
					var cars = new List<double>();
					foreach (var car in reference.Cars) cars.AddRange(new double[] { car.Index, car.WorldX, car.WorldY, car.WorldZ, car.DirectionX, car.DirectionY, car.DirectionZ, car.UpX, car.UpY, car.UpZ });
					snapshot.CarTransforms = cars.ToArray();
				}
				if (reference != null) snapshot.ReferenceTransform = new double[] { reference.WorldX, reference.WorldY, reference.WorldZ, reference.DirectionX, reference.DirectionY, reference.DirectionZ, reference.UpX, reference.UpY, reference.UpZ };
				return new IpcResponse { Type = "cabObjectSnapshot", Status = "ok", SessionId = CurrentSessionId, TrainObjects = snapshot };
			}
			if (request.Type == "getTexture")
			{
				TextureExportData texture = GetExportedTexture(request.TextureId);

				if (texture == null)
				{
					return new IpcResponse
					{
						Type = "texture",
						Status = "unavailable",
						Message = "Texture ID not found: " +
							(request.TextureId ?? "<null>"),
						TextureId = request.TextureId
					};
				}
				// Generate pixel data only when Unreal explicitly requests
				// a fallback for a file-backed texture.
				if (request.IncludePixels &&
					string.IsNullOrEmpty(texture.PixelsBase64) &&
					texture.SourceTexture != null)
				{
					string pixelTextureId =
						RegisterTexture(texture.SourceTexture, true);

					TextureExportData pixelTexture =
						GetExportedTexture(pixelTextureId);

					if (pixelTexture != null &&
						!string.IsNullOrEmpty(pixelTexture.PixelsBase64))
					{
						texture.PixelsBase64 = pixelTexture.PixelsBase64;
						if (pixelTexture != texture && !string.IsNullOrEmpty(pixelTexture.TexturePath))
						{
							pixelTexture.PixelsBase64 = null;
						}
					}
				}

				lock (TextureLock)
				{
					if (texture.IsPending &&
						(!request.IncludePixels || string.IsNullOrEmpty(texture.PixelsBase64)))
					{
						return new IpcResponse
						{
							Type = "texture",
							Status = "pending",
							TextureId = texture.TextureId,
							Message = "Texture PNG export is still running."
						};
					}

					IpcResponse textureResponse = new IpcResponse
					{
						Type = "texture",
						Status = "ok",
						TextureId = texture.TextureId,
						Width = texture.Width,
						Height = texture.Height,
						PixelFormat = texture.PixelFormat,
						Pixels =
							request.IncludePixels ||
							string.IsNullOrEmpty(texture.TexturePath)
								? texture.PixelsBase64
								: null,
						TexturePath = texture.IsPending ? null : texture.TexturePath,
						CurrentFrame = texture.CurrentFrame,
						TotalFrames = texture.TotalFrames,
						FrameInterval = texture.FrameInterval
					};
					// The response owns its strings; clear cached fallback bytes only after copying.
					if (!string.IsNullOrEmpty(texture.TexturePath))
					{
						texture.PixelsBase64 = null;
					}
					return textureResponse;
				}
			}

			if (request.Type == "control")
			{
				Translations.Command command;

				if (!TryParseControlCommand(request.Command, out command))
				{
					return new IpcResponse
					{
						Type = "error",
						Status = "error",
						Message = "Unsupported control command: [" +
							(request.Command ?? "<null>") + "]"
					};
				}

				ExternalControlQueue.Enqueue(command, request.Pressed);

				return new IpcResponse
				{
					Type = "control",
					Status = "queued",
					Message = request.Command +
						(request.Pressed ? " pressed" : " released")
				};
			}

			return new IpcResponse
			{
				Type = "error",
				Status = "error",
				Message = "Unknown request type"
			};
		}

		private static readonly string TextureCacheDirectory =
	Path.Combine(
		Path.GetTempPath(),
		"OpenBVE_UnrealTextures",
		Guid.NewGuid().ToString("N"));

		private static bool SaveRgbaTextureAsPng(
			byte[] rgba,
			int width,
			int height,
			string path)
		{
			if (rgba == null ||
				width <= 0 ||
				height <= 0 ||
				rgba.Length != checked(width * height * 4))
			{
				return false;
			}

			try
			{
				Directory.CreateDirectory(
					Path.GetDirectoryName(path));

				using (Bitmap bitmap = new Bitmap(
					width,
					height,
					System.Drawing.Imaging.PixelFormat.Format32bppArgb))
				{
					Rectangle bounds =
						new Rectangle(0, 0, width, height);

					BitmapData bitmapData = bitmap.LockBits(
						bounds,
						ImageLockMode.WriteOnly,
						System.Drawing.Imaging.PixelFormat.Format32bppArgb);

					try
					{
						byte[] bgraRow = new byte[width * 4];

						for (int y = 0; y < height; y++)
						{
							int rowOffset = y * width * 4;

							for (int x = 0; x < width; x++)
							{
								int offset = x * 4;
								int sourceOffset = rowOffset + offset;

								// Convert RGBA to BGRA for System.Drawing.
								bgraRow[offset] = rgba[sourceOffset + 2];
								bgraRow[offset + 1] = rgba[sourceOffset + 1];
								bgraRow[offset + 2] = rgba[sourceOffset];
								bgraRow[offset + 3] = rgba[sourceOffset + 3];
							}

							IntPtr destination = IntPtr.Add(
								bitmapData.Scan0,
								y * bitmapData.Stride);

							Marshal.Copy(
								bgraRow,
								0,
								destination,
								bgraRow.Length);
						}
					}
					finally
					{
						bitmap.UnlockBits(bitmapData);
					}

					bitmap.Save(path, ImageFormat.Png);
				}

				return true;
			}
			catch (Exception ex)
			{
				LogTextureExport(
					"PNG export failed: " + ex.Message);

				try
				{
					if (File.Exists(path))
					{
						File.Delete(path);
					}
				}
				catch
				{
				}

				return false;
			}
		}

		[DataContract]
		private sealed class EnvironmentData
		{
			// Direction towards the light, in OpenBVE world coordinates.
			[DataMember(Name = "lightDirection")]
			public double[] LightDirection
			{
				get; set;
			}
			[DataMember(Name = "lightColor")]
			public int[] LightColor
			{
				get; set;
			}
			[DataMember(Name = "ambientLightColor")]
			public int[] AmbientLightColor
			{
				get; set;
			}

			[DataMember(Name = "ambientLightIntensity")]
			public double AmbientLightIntensity
			{
				get; set;
			}
			[DataMember(Name = "backgroundTextureId")]
			public string BackgroundTextureId
			{
				get; set;
			}
			[DataMember(Name = "backgroundWidth")]
			public int BackgroundWidth
			{
				get; set;
			}
			[DataMember(Name = "backgroundHeight")]
			public int BackgroundHeight
			{
				get; set;
			}
			[DataMember(Name = "backgroundRepetition")]
			public double BackgroundRepetition
			{
				get; set;
			}
			[DataMember(Name = "backgroundKeepAspect")]
			public bool BackgroundKeepAspect
			{
				get; set;
			}
			[DataMember(Name = "backgroundDistance")]
			public double BackgroundDistance
			{
				get; set;
			}
		}

		// The route's .Brightness points in track order, rebuilt when the route changes.
		private static object brightnessSource;

		private static object brightnessRoute;
		private static int brightnessElementCount = -1;
		private static int brightnessEventCount = -1;
		private static readonly List<KeyValuePair<double, RouteManager2.Events.BrightnessChangeEvent>> BrightnessPoints =
			new List<KeyValuePair<double, RouteManager2.Events.BrightnessChangeEvent>>();

		// Route .Brightness (0 to 1) at the camera's position along the track.
		private static double? CurrentRouteBrightness()
		{
			var route = Program.CurrentRoute;
			var renderer = Program.Renderer;
			if (route?.Tracks == null || renderer?.CameraTrackFollower == null || !route.Tracks.ContainsKey(0))
			{
				return null;
			}

			var elements = route.Tracks[0].Elements;
			if (elements == null)
			{
				return null;
			}

			int currentEventCount = 0;
			foreach (var element in elements)
			{
				if (element.Events != null)
				{
					currentEventCount += element.Events.OfType<RouteManager2.Events.BrightnessChangeEvent>().Count();
				}
			}

			bool rebuildCache =
				!ReferenceEquals(brightnessRoute, route) ||
				!ReferenceEquals(brightnessSource, elements) ||
				brightnessElementCount != elements.Length ||
				brightnessEventCount != currentEventCount;


			if (rebuildCache)
			{
				brightnessRoute = route;
				brightnessSource = elements;
				brightnessElementCount = elements.Length;
				brightnessEventCount = currentEventCount;
				BrightnessPoints.Clear();

				foreach (var element in elements)
				{
					if (element.Events == null)
					{
						continue;
					}

					foreach (var change in element.Events.OfType<RouteManager2.Events.BrightnessChangeEvent>())
					{
						BrightnessPoints.Add(new KeyValuePair<double, RouteManager2.Events.BrightnessChangeEvent>(
							element.StartingTrackPosition + change.TrackPositionDelta, change));
					}
				}

				BrightnessPoints.Sort((x, y) => x.Key.CompareTo(y.Key));
			}

			if (BrightnessPoints.Count == 0)
			{
				return 1.0;
			}

			// Same camera position as the renderer uses for visibility.
			double position = renderer.CameraTrackFollower.TrackPosition + renderer.Camera.Alignment.Position.Z;


			// Find the first point beyond the camera.
			int low = 0;
			int high = BrightnessPoints.Count;
			while (low < high)
			{
				int middle = (low + high) / 2;
				if (BrightnessPoints[middle].Key <= position)
				{
					low = middle + 1;
				}
				else
				{
					high = middle;
				}
			}

			if (low == 0)
			{
				return BrightnessPoints[0].Value.PreviousBrightness / 255.0;
			}

			var last = BrightnessPoints[low - 1];
			if (last.Value.NextDistance <= 0.0)
			{
				return last.Value.CurrentBrightness / 255.0;
			}

			double t = Math.Min(1.0, (position - last.Key) / last.Value.NextDistance);

			double brightness =
				last.Value.CurrentBrightness * (1.0 - t) +
				last.Value.NextBrightness * t;

			return brightness / 255.0;
		}

		// Route.AmbientLight, overridden along the track by Track.AmbientLight.
		private static double[] CurrentAmbientLight()
		{
			var route = Program.CurrentRoute;
			var renderer = Program.Renderer;
			if (route == null || renderer?.CameraTrackFollower == null)
			{
				return null;
			}

			return route.Atmosphere.GetAmbientLight(
				renderer.CameraTrackFollower.TrackPosition + renderer.Camera.Alignment.Position.Z);
		}

		private static EnvironmentData BuildEnvironment()
		{
			var route = Program.CurrentRoute;
			if (route == null)
			{
				return null;
			}

			var light = route.Atmosphere.LightPosition;
			var color = route.Atmosphere.DiffuseLightColor;

			// The same value as the train snapshot, so the two never disagree.
			var ambient = CurrentAmbientLight() ?? route.Atmosphere.GetAmbientLight(0.0);
			var data = new EnvironmentData
			{
				LightDirection = new double[] { light.X, light.Y, light.Z },
				LightColor = new int[] { color.R, color.G, color.B },
				AmbientLightColor = new int[] { (int)ambient[0], (int)ambient[1], (int)ambient[2] },
				AmbientLightIntensity = ambient[3]
			};

			// Image backgrounds only; 3D background objects are not exported.
			if (route.CurrentBackground is OpenBveApi.Routes.StaticBackground background &&
				background.Texture != null)
			{
				data.BackgroundTextureId = RegisterTexture(background.Texture);
				// Headless never draws it, so it may not be loaded yet: decode to get its size.
				var image = background.Texture;
				if ((image.Width <= 0 || image.Height <= 0) && image.Origin != null &&
					image.Origin.GetTexture(out var decoded) && decoded != null)
				{
					image = decoded;
					// Keep the size so this is only done once.
					background.Texture.Size = decoded.Size;
				}
				data.BackgroundWidth = image.Width;
				data.BackgroundHeight = image.Height;
				data.BackgroundRepetition = background.Repetition;
				data.BackgroundKeepAspect = background.KeepAspectRatio;
				data.BackgroundDistance = background.BackgroundImageDistance;
			}

			return data;
		}

		private static string RegisterTexture(
	Texture texture,
	bool forcePixelExport = false)
		{
			var exportClock = System.Diagnostics.Stopwatch.StartNew();

			if (texture == null)
			{
				return null;
			}

			int frame = Math.Max(0, texture.CurrentFrame);

			if (!forcePixelExport)
			{
				lock (TextureLock)
				{
					Dictionary<int, string> frameIds;

					if (TextureFrameIds.TryGetValue(texture, out frameIds))
					{
						string cachedId;

						if (frameIds.TryGetValue(frame, out cachedId))
						{
							return cachedId;
						}
					}
				}
			}

			// A texture OpenBVE has not drawn yet (e.g. behind the camera) has no size.
			// Decode it here: the mesh definition naming it is only sent once.
			Texture key = texture;
			bool decodedHere = false;
			var decodeClock = System.Diagnostics.Stopwatch.StartNew();
			if ((texture.Size.X <= 0 || texture.Size.Y <= 0) && texture.Origin != null &&
				texture.Origin.GetTexture(out Texture decoded) && decoded != null)
			{
				texture = decoded;
				decodedHere = true;
			}
			decodeClock.Stop();

			if (texture.Origin is PathOrigin pathOrigin)
			{
				TextureParameters parameters = pathOrigin.Parameters;


			}
			else
			{

			}

			try
			{


				int width = (int)texture.Size.X;
				int height = (int)texture.Size.Y;


				if (width <= 0 || height <= 0)
				{
					return null;
				}



				string texturePath = null;


				PathOrigin directpathOrigin = key.Origin as PathOrigin;

				if (directpathOrigin != null)
				{
					TextureParameters parameters = directpathOrigin.Parameters;

					if (parameters == null ||
						(parameters.ClipRegion == null &&
						 parameters.TransparentColor == null &&
						 parameters.TransparencyTexture == null &&
						 !parameters.FirstColorTransparent))
					{
						texturePath = directpathOrigin.Path;
					}
				}
				// Fast path: export the original file reference without
				// decoding or converting its pixels in OpenBVE.
				if (!forcePixelExport && !string.IsNullOrEmpty(texturePath))
				{
					lock (TextureLock)
					{
						string textureId = "texture_" + CurrentSessionId + "_" + NextTextureId++;

						var data = new TextureExportData
						{
							TextureId = textureId,
							Width = width,
							Height = height,
							PixelFormat = "RGBA8",
							TexturePath = texturePath,
							PixelsBase64 = null,
							SourceTexture = key,
							CurrentFrame = frame,
							TotalFrames = Math.Max(1, texture.TotalFrames),
							FrameInterval = texture.FrameInterval,
						};

						ExportedTextures.Add(textureId, data);

						Dictionary<int, string> frameIds;

						if (!TextureFrameIds.TryGetValue(key, out frameIds))
						{
							frameIds = new Dictionary<int, string>();
							TextureFrameIds.Add(key, frameIds);
						}

						frameIds[frame] = textureId;

						return textureId;
					}
				}


				int pixelCount = checked(width * height);
				int rgbaLength = checked(pixelCount * 4);

				byte[] rgba = new byte[rgbaLength];

				var byteReadClock = System.Diagnostics.Stopwatch.StartNew();
				byte[] sourceBytes = texture.Bytes;
				byteReadClock.Stop();
				// The array stays usable here; this stops it being retained afterwards.
				if (!decodedHere && !texture.MultipleFrames)
				{
					texture.ReleaseBytes();
				}

				if (sourceBytes == null)
				{
					throw new Exception("Texture.Bytes returned null.");
				}

				int sourceBytesPerPixel = texture.PixelFormat.BytesPerPixel();

				if (sourceBytes.Length < pixelCount * sourceBytesPerPixel)
				{
					throw new Exception(
						"Texture byte array is too short. Expected at least " +
						(pixelCount * sourceBytesPerPixel) +
						" bytes, got " + sourceBytes.Length);
				}

				var conversionClock = System.Diagnostics.Stopwatch.StartNew();
				for (int i = 0; i < pixelCount; i++)
				{
					int offset = i * 4;
					int sourceOffset = i * sourceBytesPerPixel;

					byte r = 0;
					byte g = 0;
					byte b = 0;
					byte a = 255;

					switch (texture.PixelFormat)
					{
						case OpenBveApi.Textures.PixelFormat.Grayscale:
							r = g = b = sourceBytes[sourceOffset];
							break;

						case OpenBveApi.Textures.PixelFormat.GrayscaleAlpha:
							r = g = b = sourceBytes[sourceOffset];
							a = sourceBytes[sourceOffset + 1];
							break;

						case OpenBveApi.Textures.PixelFormat.RGB:
							r = sourceBytes[sourceOffset];
							g = sourceBytes[sourceOffset + 1];
							b = sourceBytes[sourceOffset + 2];
							break;

						case OpenBveApi.Textures.PixelFormat.RGBAlpha:
							r = sourceBytes[sourceOffset];
							g = sourceBytes[sourceOffset + 1];
							b = sourceBytes[sourceOffset + 2];
							a = sourceBytes[sourceOffset + 3];
							break;

						case OpenBveApi.Textures.PixelFormat.Paletted:
							{
								int paletteIndex = sourceBytes[i] & 0xFF;

								if (texture.Palette32 != null &&
									paletteIndex < texture.Palette32.Length)
								{
									var color = texture.Palette32[paletteIndex];

									r = color.R;
									g = color.G;
									b = color.B;
									a = color.A;
								}
								else if (texture.Palette != null &&
										 paletteIndex < texture.Palette.Length)
								{
									var color = texture.Palette[paletteIndex];

									r = color.R;
									g = color.G;
									b = color.B;
								}

								break;
							}

						default:
							throw new Exception(
								"Unsupported texture pixel format: " +
								texture.PixelFormat);
					}

					rgba[offset] = r;
					rgba[offset + 1] = g;
					rgba[offset + 2] = b;
					rgba[offset + 3] = a;
				}

				conversionClock.Stop();
				var hashClock = System.Diagnostics.Stopwatch.StartNew();
				byte[] hashInput = new byte[rgba.Length + 8];

				Buffer.BlockCopy(
					BitConverter.GetBytes(width),
					0,
					hashInput,
					0,
					4);

				Buffer.BlockCopy(
					BitConverter.GetBytes(height),
					0,
					hashInput,
					4,
					4);

				Buffer.BlockCopy(
					rgba,
					0,
					hashInput,
					8,
					rgba.Length);

				byte[] hashBytes;

				using (SHA256 sha = SHA256.Create())
				{
					hashBytes = sha.ComputeHash(hashInput);
				}

				string hash = Convert.ToBase64String(hashBytes);
				hashClock.Stop();
				var outputClock = System.Diagnostics.Stopwatch.StartNew();
				var outputLockWaitClock = System.Diagnostics.Stopwatch.StartNew();

				lock (TextureLock)
				{
					outputLockWaitClock.Stop();
					var outputWorkClock = System.Diagnostics.Stopwatch.StartNew();
					string existingId;

					if (TextureHashToId.TryGetValue(hash, out existingId))
					{
						// If Unreal explicitly requests pixel data, populate the
						// existing record even when this texture was already exported as PNG.
						if (forcePixelExport)
						{
							TextureExportData existingTexture;

							if (ExportedTextures.TryGetValue(
								existingId,
								out existingTexture))
							{
								existingTexture.PixelsBase64 =
									Convert.ToBase64String(rgba);
							}
						}

						Dictionary<int, string> frameIds;

						if (!TextureFrameIds.TryGetValue(key, out frameIds))
						{
							frameIds = new Dictionary<int, string>();
							TextureFrameIds.Add(key, frameIds);
						}

						frameIds[frame] = existingId;
						outputWorkClock.Stop();
						outputClock.Stop();
						LogTFOIpc("Texture export timing | Size=" + width + "x" + height + " | CacheHit=true | DecodeMs=" + decodeClock.Elapsed.TotalMilliseconds.ToString("F2") + " | BytesMs=" + byteReadClock.Elapsed.TotalMilliseconds.ToString("F2") + " | ConvertMs=" + conversionClock.Elapsed.TotalMilliseconds.ToString("F2") + " | HashMs=" + hashClock.Elapsed.TotalMilliseconds.ToString("F2") + " | OutputLockWaitMs=" + outputLockWaitClock.Elapsed.TotalMilliseconds.ToString("F2") + " | OutputWorkMs=" + outputWorkClock.Elapsed.TotalMilliseconds.ToString("F2") + " | OutputMs=" + outputClock.Elapsed.TotalMilliseconds.ToString("F2") + " | TotalMs=" + exportClock.Elapsed.TotalMilliseconds.ToString("F2"));
						return existingId;
					}

					string textureId =
						"texture_" + CurrentSessionId + "_" + NextTextureId++;

					string exportedTexturePath = texturePath;
					string pixelsBase64 = null;
					string pendingPngPath = null;
					bool isPending = false;

					if (forcePixelExport)
					{
						// Preserve the existing Base64 fallback when explicitly requested.
						pixelsBase64 = Convert.ToBase64String(rgba);
					}
					else
					{
						string hashFileName =
							BitConverter.ToString(hashBytes).Replace("-", "");

						exportedTexturePath = Path.Combine(
							TextureCacheDirectory,
							hashFileName + ".png");

						if (!File.Exists(exportedTexturePath))
						{
							pendingPngPath = exportedTexturePath;
							exportedTexturePath = null;
							isPending = true;
						}
					}

					var data = new TextureExportData
					{
						TextureId = textureId,
						Width = width,
						Height = height,
						PixelFormat = "RGBA8",
						TexturePath = exportedTexturePath,
						PixelsBase64 = pixelsBase64,
						IsPending = isPending,

						CurrentFrame = frame,
						TotalFrames = Math.Max(1, texture.TotalFrames),
						FrameInterval = texture.FrameInterval,
						SourceTexture = key,
					};

					ExportedTextures.Add(textureId, data);
					TextureHashToId.Add(hash, textureId);

					if (isPending)
					{
						PngExportJob job = new PngExportJob
						{
							Rgba = rgba,
							Width = width,
							Height = height,
							FinalPath = pendingPngPath,
							Export = data,
							EnqueuedTimestamp = System.Diagnostics.Stopwatch.GetTimestamp()
						};
						if (!PngExportQueue.TryAdd(job))
						{
							// Never block the IPC request on a saturated encoder queue.
							data.IsPending = false;
							data.PixelsBase64 = Convert.ToBase64String(rgba);
							LogTFOIpc("Texture PNG queue full; using Base64 fallback | Size=" + width + "x" + height);
						}
					}

					Dictionary<int, string> registeredFrameIds;

					if (!TextureFrameIds.TryGetValue(key, out registeredFrameIds))
					{
						registeredFrameIds = new Dictionary<int, string>();
						TextureFrameIds.Add(key, registeredFrameIds);
					}

					registeredFrameIds[frame] = textureId;
					outputWorkClock.Stop();
					outputClock.Stop();
					LogTFOIpc("Texture export timing | Size=" + width + "x" + height + " | CacheHit=false | DecodeMs=" + decodeClock.Elapsed.TotalMilliseconds.ToString("F2") + " | BytesMs=" + byteReadClock.Elapsed.TotalMilliseconds.ToString("F2") + " | ConvertMs=" + conversionClock.Elapsed.TotalMilliseconds.ToString("F2") + " | HashMs=" + hashClock.Elapsed.TotalMilliseconds.ToString("F2") + " | OutputLockWaitMs=" + outputLockWaitClock.Elapsed.TotalMilliseconds.ToString("F2") + " | OutputWorkMs=" + outputWorkClock.Elapsed.TotalMilliseconds.ToString("F2") + " | OutputMs=" + outputClock.Elapsed.TotalMilliseconds.ToString("F2") + " | TotalMs=" + exportClock.Elapsed.TotalMilliseconds.ToString("F2"));

					return textureId;
				}
			}
			catch (Exception ex)
			{


				return null;
			}
		}

		private static List<ObjectState> GetActiveTrainObjects(
	out HashSet<ObjectState> interiorObjects)
		{
			var result = new List<ObjectState>();
			interiorObjects = new HashSet<ObjectState>();

			TrainObjectCar.Clear();
			var train = TrainManagerBase.PlayerTrain;

			if (train == null || train.Cars == null)
			{
				return result;
			}

			int carIndex = 0;

			foreach (var car in train.Cars)
			{
				if (car == null)
				{
					carIndex++;
					continue;
				}

				int objectsBeforeCar = result.Count;

				AddCarSectionObjects(
					result,
					interiorObjects,
					car,
					CarSectionType.Exterior,
					false);

				int objectsBeforeInterior = result.Count;

				AddCarSectionObjects(
					result,
					interiorObjects,
					car,
					CarSectionType.Interior,
					true);

				// Couplers and bogies belong to this car, not to the scenery.
				AddRunningGear(result, car);

				for (int i = objectsBeforeCar; i < result.Count; i++)
				{
					TrainObjectCar[result[i]] = car.Index;
				}

				// Diagnose the driver's interior section once per application run.
				if (!hasLoggedPanelDiagnostics &&
					carIndex == train.DriverCar)
				{
					hasLoggedPanelDiagnostics = true;

					int groupCount = 0;
					int totalElements = 0;
					int validStateElements = 0;
					int validObjectElements = 0;
					int validMeshElements = 0;
					int fullyValidElements = 0;

					CarSection interiorSection;

					if (car.CarSections != null &&
						car.CarSections.TryGetValue(
							CarSectionType.Interior,
							out interiorSection) &&
						interiorSection != null &&
						interiorSection.Groups != null)
					{
						groupCount = interiorSection.Groups.Length;

						foreach (var group in interiorSection.Groups)
						{
							if (group == null || group.Elements == null)
							{
								continue;
							}

							foreach (var element in group.Elements)
							{
								if (element == null)
								{
									continue;
								}

								totalElements++;

								bool validState = element.CurrentState >= 0;
								bool validObject = element.internalObject != null;
								bool validMesh =
									validObject &&
									element.internalObject.Prototype != null &&
									element.internalObject.Prototype.Mesh != null;

								if (validState)
								{
									validStateElements++;
								}

								if (validObject)
								{
									validObjectElements++;
								}

								if (validMesh)
								{
									validMeshElements++;
								}

								if (validState && validMesh)
								{
									fullyValidElements++;
								}
							}
						}

						LogPanelDebug(string.Format(
	"Driver car: {0} | " +
	"Interior groups: {1} | Total elements: {2} | " +
	"Valid states: {3} | Valid objects: {4} | " +
	"Valid meshes: {5} | Fully valid: {6} | " +
	"Exported from active groups: {7}",
	carIndex,
	groupCount,
	totalElements,
	validStateElements,
	validObjectElements,
	validMeshElements,
	fullyValidElements,
	result.Count - objectsBeforeInterior));
					}
					else
					{
						LogPanelDebug(string.Format(
	"Driver car {0} has no Interior section.",
	carIndex));
					}
				}

				carIndex++;
			}

			return result;
		}

		// The coupler and bogie objects currently in use on one car.
		private static void AddRunningGear(List<ObjectState> result, CarBase car)
		{
			AddCurrentSection(result, car.Coupler?.CarSections, car.Coupler?.CurrentCarSection ?? -1);
			AddCurrentSection(result, car.FrontBogie?.CarSections, car.FrontBogie?.CurrentCarSection ?? -1);
			AddCurrentSection(result, car.RearBogie?.CarSections, car.RearBogie?.CurrentCarSection ?? -1);
		}

		private static void AddCurrentSection(List<ObjectState> result, CarSection[] sections, int current)
		{
			if (sections == null || current < 0 || current >= sections.Length ||
				sections[current]?.Groups == null || sections[current].Groups.Length == 0)
			{
				return;
			}

			foreach (var element in sections[current].Groups[0].Elements)
			{
				var state = element?.internalObject;
				if (state?.Prototype?.Mesh != null)
				{
					result.Add(state);
				}
			}
		}

		// Every section and group of the player's train and bogies, shown or not.
		private static HashSet<ObjectState> GetAllPlayerTrainObjects()
		{
			var result = new HashSet<ObjectState>();
			var train = TrainManagerBase.PlayerTrain;
			if (train?.Cars == null)
			{
				return result;
			}

			foreach (var car in train.Cars)
			{
				if (car == null)
				{
					continue;
				}

				IEnumerable<CarSection> sections = car.CarSections.Values;
				foreach (var bogie in new[] { car.FrontBogie, car.RearBogie })
				{
					if (bogie?.CarSections != null)
					{
						sections = sections.Concat(bogie.CarSections);
					}
				}

				foreach (var section in sections)
				{
					if (section?.Groups == null)
					{
						continue;
					}

					foreach (var group in section.Groups)
					{
						if (group?.Elements == null)
						{
							continue;
						}

						foreach (var element in group.Elements)
						{
							if (element?.internalObject != null)
							{
								result.Add(element.internalObject);
							}
						}
					}
				}
			}

			return result;
		}

		private static void AddCarSectionObjects(
			List<ObjectState> result,
			HashSet<ObjectState> interiorObjects,
			CarBase car,
			CarSectionType sectionType,
			bool isInterior)
		{
			if (!car.CarSections.TryGetValue(
				sectionType,
				out CarSection section) ||
				section == null ||
				section.Groups == null ||
				section.Groups.Length == 0)
			{
				return;
			}

			// Group 0 is always active.
			AddGroupObjects(
				result,
				interiorObjects,
				section.Groups[0],
				isInterior);

			// Only the currently selected additional group is active.
			int additionalGroup = section.CurrentAdditionalGroup + 1;

			if (additionalGroup >= 0 &&
				additionalGroup < section.Groups.Length &&
				additionalGroup != 0)
			{
				AddGroupObjects(
					result,
					interiorObjects,
					section.Groups[additionalGroup],
					isInterior);
			}
		}

		private static bool IsStaticElement(AnimatedObject e)
		{
			return (e.States == null || e.States.Length <= 1) && !e.isTimeTableObject &&
				e.StateFunction == null && e.ColorFunction == null && e.LEDFunction == null &&
				e.TrackFollowerFunction == null &&
				e.ScaleXFunction == null && e.ScaleYFunction == null && e.ScaleZFunction == null &&
				e.TranslateXFunction == null && e.TranslateYFunction == null && e.TranslateZFunction == null &&
				e.RotateXFunction == null && e.RotateYFunction == null && e.RotateZFunction == null &&
				e.TextureShiftXFunction == null && e.TextureShiftYFunction == null;
		}

		private static void AddGroupObjects(
			List<ObjectState> result,
			HashSet<ObjectState> interiorObjects,
			ElementsGroup group,
			bool isInterior)
		{
			if (group == null || group.Elements == null)
			{
				return;
			}

			foreach (var element in group.Elements)
			{
				if (element == null || element.CurrentState < 0)
				{
					continue;
				}

				ObjectState state = element.internalObject;

				if (state != null &&
					state.Prototype != null &&
					state.Prototype.Mesh != null)
				{
					result.Add(state);

					if (isInterior && IsStaticElement(element))
					{
						StaticCabObjects.Add(state);
					}
					else
					{
						StaticCabObjects.Remove(state);
					}

					if (isInterior)
					{
						interiorObjects.Add(state);
					}
				}
			}
		}
		private static bool StaticLifecycleChanged(ObjectState state, StaticLifecycleState previous)
		{
			if (!ReferenceEquals(previous.Prototype, state.Prototype) ||
				previous.Blend != (int)state.DaytimeNighttimeBlend ||
				previous.Transform == null || previous.Transform.Length < 18)
			{
				return true;
			}

			var m = state.ModelMatrix;
			double[] old = previous.Transform;
			return old[0] != m.Row0.X || old[1] != m.Row0.Y || old[2] != m.Row0.Z || old[3] != m.Row0.W ||
				old[4] != m.Row1.X || old[5] != m.Row1.Y || old[6] != m.Row1.Z || old[7] != m.Row1.W ||
				old[8] != m.Row2.X || old[9] != m.Row2.Y || old[10] != m.Row2.Z || old[11] != m.Row2.W ||
				old[12] != m.Row3.X || old[13] != m.Row3.Y || old[14] != m.Row3.Z || old[15] != m.Row3.W ||
				old[16] != state.TextureTranslation.Row3.X || old[17] != state.TextureTranslation.Row3.Y;
		}

		private static void TrackStaticLifecycle(ObjectState state, int instanceId, StaticObjectSnapshot snapshot)
		{
			var m = state.ModelMatrix;
			double[] transform =
			{
				m.Row0.X, m.Row0.Y, m.Row0.Z, m.Row0.W,
				m.Row1.X, m.Row1.Y, m.Row1.Z, m.Row1.W,
				m.Row2.X, m.Row2.Y, m.Row2.Z, m.Row2.W,
				m.Row3.X, m.Row3.Y, m.Row3.Z, m.Row3.W,
				state.TextureTranslation.Row3.X, state.TextureTranslation.Row3.Y
			};
			int blend = (int)state.DaytimeNighttimeBlend;
			if (snapshot.LifecycleCreatedInstanceIds == null)
				snapshot.LifecycleCreatedInstanceIds = new List<int>();
			if (snapshot.LifecycleUpdatedInstanceIds == null)
				snapshot.LifecycleUpdatedInstanceIds = new List<int>();
			if (!StaticLifecycle.TryGetValue(state, out StaticLifecycleState previous))
				snapshot.LifecycleCreatedInstanceIds.Add(instanceId);
			else if (!ReferenceEquals(previous.Prototype, state.Prototype) ||
				previous.Blend != blend || !transform.SequenceEqual(previous.Transform))
				snapshot.LifecycleUpdatedInstanceIds.Add(instanceId);
			StaticLifecycle[state] = new StaticLifecycleState { Prototype = state.Prototype, Transform = transform, Blend = blend };
		}

		private static StaticObjectSnapshot BuildObjectSnapshot(
	IEnumerable<ObjectState> states,
	bool onlyVisible,
	HashSet<ObjectState> interiorObjects = null,
			Dictionary<ObjectState, int> stableInstanceIds = null,
			double buildBudgetMilliseconds = 0)
		{
			var buildClock = System.Diagnostics.Stopwatch.StartNew();
			var result = new StaticObjectSnapshot
			{
				Type = "staticObjectSnapshot",
				Status = "ok",
				MeshDefinitions = new List<StaticMeshData>(),
				Instances = new List<StaticObjectInstanceData>()
			};



			int instanceId = 0;
			HashSet<int> includedMeshDefinitionIds = new HashSet<int>();

			foreach (ObjectState state in states)
			{
				if (state == null)
				{
					continue;
				}

				if (onlyVisible &&
					!Program.Renderer.VisibleObjects.Objects.ContainsKey(state))
				{
					continue;
				}

				int currentInstanceId = instanceId++;
				if (stableInstanceIds != null && !stableInstanceIds.TryGetValue(state, out currentInstanceId))
				{
					currentInstanceId = ReferenceEquals(stableInstanceIds, StaticInstanceIds)
						? NextStaticInstanceId++
						: ReferenceEquals(stableInstanceIds, TrainInstanceIds)
							? NextTrainInstanceId++
							: ReferenceEquals(stableInstanceIds, CabInstanceIds)
								? NextCabInstanceId++
								: ReferenceEquals(stableInstanceIds, TFOInstanceIds)
									? NextTFOInstanceId++
									: NextDynamicInstanceId++;
					stableInstanceIds.Add(state, currentInstanceId);
				}

				if (ReferenceEquals(stableInstanceIds, TrainInstanceIds) || ReferenceEquals(stableInstanceIds, CabInstanceIds))
				{
					if (result.ActiveInstanceIds == null)
					{
						result.ActiveInstanceIds = new List<int>();
					}
					result.ActiveInstanceIds.Add(currentInstanceId);

					// A camera-placed (2D) cab moves with the view, so none of it is static there.
					var restriction = Program.Renderer.Camera.CurrentRestriction;
					bool carFixed =
						restriction == OpenBveApi.Graphics.CameraRestrictionMode.NotAvailable ||
						restriction == OpenBveApi.Graphics.CameraRestrictionMode.Restricted3D;
					var mode = Program.Renderer.Camera.CurrentMode;
					bool hiddenExterior =
						(mode == OpenBveApi.Runtime.CameraViewMode.Interior ||
						 mode == OpenBveApi.Runtime.CameraViewMode.InteriorLookAhead) &&
						(interiorObjects == null || !interiorObjects.Contains(state));
					if (hiddenExterior || carFixed && StaticCabObjects.Contains(state))
					{
						int blend = (int)state.DaytimeNighttimeBlend;
						if (SentStaticCab.TryGetValue(state, out int sentBlend) && sentBlend == blend)
						{
							continue;
						}
						SentStaticCab[state] = blend;
					}
					else
					{
						SentStaticCab.Remove(state);
					}
				}

				if (ReferenceEquals(stableInstanceIds, DynamicInstanceIds) || ReferenceEquals(stableInstanceIds, TFOInstanceIds))
				{
					if (result.ActiveInstanceIds == null)
					{
						result.ActiveInstanceIds = new List<int>();
					}
					result.ActiveInstanceIds.Add(currentInstanceId);
					bool isTFO = ReferenceEquals(stableInstanceIds, TFOInstanceIds);
					bool isDynamicScenery = ReferenceEquals(stableInstanceIds, DynamicInstanceIds);
					if ((isTFO || isDynamicScenery) &&
						(state.Prototype == null || !TFOMeshDefinitionCache.ContainsKey(state.Prototype) ||
						 TFOPendingTextureCounts.ContainsKey(state.Prototype)))
					{
						// Do not mark an instance unchanged until its shared mesh/texture
						// preparation has completed.
						continue;
					}
					if (SceneryUnchanged(state, currentInstanceId, isTFO))
					{
						continue;
					}
				}

				if (ReferenceEquals(stableInstanceIds, StaticInstanceIds))
				{
					// Out of time: leave objects that need a mesh built for the next update.
					// They are not marked as sent, so they are picked up again.
					if (buildBudgetMilliseconds > 0 &&
						buildClock.Elapsed.TotalMilliseconds >= buildBudgetMilliseconds &&
						NeedsStaticMeshDefinition(state.Prototype))
					{
						continue;
					}

					if (result.ActiveInstanceIds == null)
					{
						result.ActiveInstanceIds = new List<int>();
					}
					result.ActiveInstanceIds.Add(currentInstanceId);
					LiveStatic.Add(state);
					TrackStaticLifecycle(state, currentInstanceId, result);

					// Retry visible instances periodically because a failed pipe write happens after this state is marked sent.
					int blend = (int)state.DaytimeNighttimeBlend;
					int now = Environment.TickCount;
					if (SentStatic.TryGetValue(state, out var sent) && sent.Key == blend &&
						unchecked(now - sent.Value) < 10000 + currentInstanceId % 50 * 100)
					{
						continue;
					}
					SentStatic[state] = new KeyValuePair<int, int>(blend, now);
				}

				StaticObject prototype = state.Prototype;
				int meshId;

				if (!MeshIds.TryGetValue(prototype, out meshId))
				{
					meshId = NextMeshId++;
					MeshIds.Add(prototype, meshId);
				}

				bool isTFOInstance = ReferenceEquals(stableInstanceIds, TFOInstanceIds);
				bool isDynamicSceneryInstance = ReferenceEquals(stableInstanceIds, DynamicInstanceIds);
				bool usesPreparedSceneryMesh = isTFOInstance || isDynamicSceneryInstance;
				StaticMeshData cachedSceneryMesh = null;
				if (usesPreparedSceneryMesh &&
					(!TFOMeshDefinitionCache.TryGetValue(prototype, out cachedSceneryMesh) ||
					 TFOPendingTextureCounts.ContainsKey(prototype)))
				{
					// Do not send an instance until its mesh and texture IDs are ready.
					continue;
				}

				// The Unreal importer caches definitions by meshId for the whole connection.
				if (includedMeshDefinitionIds.Add(meshId) &&
					((ReferenceEquals(stableInstanceIds, TrainInstanceIds) || ReferenceEquals(stableInstanceIds, CabInstanceIds))
						? SentTrainMeshIds.Add(meshId)
						: ReferenceEquals(stableInstanceIds, DynamicInstanceIds)
						? ShouldSendDynamicMeshDefinition(meshId)
						: isTFOInstance
							? ShouldSendTFOMeshDefinition(meshId)
							: ShouldSendStaticMeshDefinition(meshId)))
				{
					if (usesPreparedSceneryMesh)
					{
						result.MeshDefinitions.Add(cachedSceneryMesh);
					}
					else
					{
						var definitionClock = System.Diagnostics.Stopwatch.StartNew();
						result.MeshDefinitions.Add(BuildTFOMeshDefinition(prototype, meshId));
						if (definitionClock.Elapsed.TotalMilliseconds >= 200.0)
						{
							LogTFOIpc("Slow mesh definition | MeshId=" + meshId +
								" | Vertices=" + prototype.Mesh.Vertices.Length +
								" | Faces=" + prototype.Mesh.Faces.Length +
								" | Materials=" + prototype.Mesh.Materials.Length +
								" | ElapsedMs=" + definitionClock.Elapsed.TotalMilliseconds.ToString("F1"));
						}
					}
				}

				var matrix = state.ModelMatrix;
				var animatedRotation = state.AnimatedRotation;
				var animatedRotationX = state.AnimatedRotationX;
				var animatedRotationY = state.AnimatedRotationY;
				var animatedRotationZ = state.AnimatedRotationZ;
				var animatedRotationXDirection = state.AnimatedRotationXDirection;

				result.Instances.Add(new StaticObjectInstanceData
				{
					InstanceId = currentInstanceId,
					MeshId = meshId,
					CarIndex = ReferenceEquals(stableInstanceIds, TFOInstanceIds)
	? (TFOObjectCar.TryGetValue(state, out int tfoCar) ? tfoCar : -1)
	: (!ReferenceEquals(stableInstanceIds, StaticInstanceIds) && TrainObjectCar.TryGetValue(state, out int carOfObject) ? carOfObject : -1),
					TextureOffset = state.TextureTranslation.Row3.X == 0.0 && state.TextureTranslation.Row3.Y == 0.0
	? null
	: new double[] { state.TextureTranslation.Row3.X, state.TextureTranslation.Row3.Y },
					WorldPosition = new[] { Trim(state.WorldPosition.X), Trim(state.WorldPosition.Y), Trim(state.WorldPosition.Z) },
					ModelMatrix = new[] {
					   Trim(matrix.Row0.X), Trim(matrix.Row0.Y), Trim(matrix.Row0.Z), Trim(matrix.Row0.W),
					   Trim(matrix.Row1.X), Trim(matrix.Row1.Y), Trim(matrix.Row1.Z), Trim(matrix.Row1.W),
					   Trim(matrix.Row2.X), Trim(matrix.Row2.Y), Trim(matrix.Row2.Z), Trim(matrix.Row2.W),
					   Trim(matrix.Row3.X), Trim(matrix.Row3.Y), Trim(matrix.Row3.Z), Trim(matrix.Row3.W)
				   },
					AnimatedRotationMatrix = interiorObjects == null || !interiorObjects.Contains(state) ? null : new[] {
					   Trim(animatedRotation.Row0.X), Trim(animatedRotation.Row0.Y), Trim(animatedRotation.Row0.Z), Trim(animatedRotation.Row0.W),
					   Trim(animatedRotation.Row1.X), Trim(animatedRotation.Row1.Y), Trim(animatedRotation.Row1.Z), Trim(animatedRotation.Row1.W),
					   Trim(animatedRotation.Row2.X), Trim(animatedRotation.Row2.Y), Trim(animatedRotation.Row2.Z), Trim(animatedRotation.Row2.W),
					   Trim(animatedRotation.Row3.X), Trim(animatedRotation.Row3.Y), Trim(animatedRotation.Row3.Z), Trim(animatedRotation.Row3.W)
				   },
					AnimatedRotationXMatrix = interiorObjects == null || !interiorObjects.Contains(state) ? null : new[] {
					   Trim(animatedRotationX.Row0.X), Trim(animatedRotationX.Row0.Y), Trim(animatedRotationX.Row0.Z), Trim(animatedRotationX.Row0.W),
					   Trim(animatedRotationX.Row1.X), Trim(animatedRotationX.Row1.Y), Trim(animatedRotationX.Row1.Z), Trim(animatedRotationX.Row1.W),
					   Trim(animatedRotationX.Row2.X), Trim(animatedRotationX.Row2.Y), Trim(animatedRotationX.Row2.Z), Trim(animatedRotationX.Row2.W),
					   Trim(animatedRotationX.Row3.X), Trim(animatedRotationX.Row3.Y), Trim(animatedRotationX.Row3.Z), Trim(animatedRotationX.Row3.W)
				   },
					AnimatedRotationYMatrix = null,
					AnimatedRotationZMatrix = null,
					AnimatedRotationXDirection = interiorObjects == null || !interiorObjects.Contains(state) ? null : new[] {
					   animatedRotationXDirection.X,
					   animatedRotationXDirection.Y,
					   animatedRotationXDirection.Z
				   },
					StartingDistance = state.StartingDistance,
					EndingDistance = state.EndingDistance,
					DaytimeNighttimeBlend = state.DaytimeNighttimeBlend,
					DisableShadowCasting = state.DisableShadowCasting,
					IsInterior =
	interiorObjects != null &&
	interiorObjects.Contains(state),
				});
			}

			return result;
		}

		private static StaticMeshData BuildTFOMeshDefinition(StaticObject prototype, int meshId, bool deferTextureRegistration = false)
		{
			var mesh = prototype.Mesh;
			var meshData = new StaticMeshData
			{
				MeshId = meshId,
				Vertices = new List<double[]>(),
				Faces = new List<StaticFaceData>(),
				Materials = new List<StaticMaterialData>()
			};

			foreach (var vertex in mesh.Vertices)
			{
				meshData.Vertices.Add(new[]
				{
					Trim(vertex.Coordinates.X), Trim(vertex.Coordinates.Y), Trim(vertex.Coordinates.Z),
					Trim(vertex.TextureCoordinates.X), Trim(vertex.TextureCoordinates.Y)
				});
			}

			foreach (var face in mesh.Faces)
			{
				var faceData = new StaticFaceData
				{
					MaterialIndex = face.Material,
					Flags = (int)face.Flags,
					Vertices = new List<StaticFaceVertexData>()
				};
				foreach (var faceVertex in face.Vertices)
				{
					faceData.Vertices.Add(new StaticFaceVertexData
					{
						Index = faceVertex.Index,
						Normal = new[] { Trim(faceVertex.Normal.X), Trim(faceVertex.Normal.Y), Trim(faceVertex.Normal.Z) }
					});
				}
				meshData.Faces.Add(faceData);
			}

			foreach (var material in mesh.Materials)
			{
				var materialData = new StaticMaterialData
				{
					Color = new[] { (int)material.Color.R, (int)material.Color.G, (int)material.Color.B, (int)material.Color.A },
					EmissiveColor = new[] { (int)material.EmissiveColor.R, (int)material.EmissiveColor.G, (int)material.EmissiveColor.B, (int)material.EmissiveColor.A },
					TransparentColor = new[] { (int)material.TransparentColor.R, (int)material.TransparentColor.G, (int)material.TransparentColor.B },
					Flags = (int)material.Flags,
					BlendMode = (int)material.BlendMode,
					HasDaytimeTexture = material.DaytimeTexture != null,
					HasNighttimeTexture = material.NighttimeTexture != null,
					HasLightMapTexture = material.LightMapTexture != null,
					DaytimeTextureId = deferTextureRegistration ? null : RegisterTexture(material.DaytimeTexture),
					NighttimeTextureId = deferTextureRegistration ? null : RegisterTexture(material.NighttimeTexture),
					LightMapTextureId = null
				};
				meshData.Materials.Add(materialData);

				if (deferTextureRegistration)
				{
					int pendingCount = 0;
					if (material.DaytimeTexture != null)
					{
						PendingTFOTextures.Enqueue(new PendingTFOTextureRegistration { Prototype = prototype, Texture = material.DaytimeTexture, Material = materialData, IsNighttime = false });
						pendingCount++;
					}
					if (material.NighttimeTexture != null)
					{
						PendingTFOTextures.Enqueue(new PendingTFOTextureRegistration { Prototype = prototype, Texture = material.NighttimeTexture, Material = materialData, IsNighttime = true });
						pendingCount++;
					}
					if (pendingCount > 0)
					{
						TFOPendingTextureCounts.TryGetValue(prototype, out int existingCount);
						TFOPendingTextureCounts[prototype] = existingCount + pendingCount;
					}
				}
			}

			return meshData;
		}

		// Six decimals is a micrometre; full doubles only made the JSON longer.
		private static double Trim(double value)
		{
			return Math.Round(value, 6);
		}

		private static void ResetTextureRegistry()
		{
			lock (TextureLock)
			{
				ExportedTextures.Clear();
				TextureHashToId.Clear();
				NextTextureId = 0;
				TextureFrameIds.Clear();
			}
		}
		private static void ResetMeshRegistry()
		{
			MeshIds.Clear();
			NextMeshId = 0;
			TFOMeshDefinitionCache.Clear();
			PendingTFOMeshDefinitions.Clear();
			QueuedTFOMeshDefinitions.Clear();
			PendingTFOTextures.Clear();
			TFOPendingTextureCounts.Clear();
			StaticInstanceIds.Clear();
			NextStaticInstanceId = 0;
			StaticLifecycle.Clear();
			DynamicInstanceIds.Clear();
			NextDynamicInstanceId = 1000000;
			TrainInstanceIds.Clear();
			NextTrainInstanceId = 0;
			CabInstanceIds.Clear();
			NextCabInstanceId = 2000000;
			TFOInstanceIds.Clear();
			NextTFOInstanceId = 3000000;
			SentTFO.Clear();
			SentTFOMeshDefinitionTicks.Clear();
			SentMeshIds.Clear();

			SentStaticMeshDefinitionTicks.Clear();
			SentTrainMeshIds.Clear();
			SentStaticCab.Clear();
			SentDynamic.Clear();
			SentStatic.Clear();
			SentDynamicMeshDefinitionTicks.Clear();
		}

		private static T Deserialize<T>(string json)
		{
			DataContractJsonSerializer serializer = SerializerCache<T>.Get();

			using (MemoryStream stream =
				new MemoryStream(Encoding.UTF8.GetBytes(json)))
			{
				return (T)serializer.ReadObject(stream);
			}
		}

		// Response frame: payload length (4 bytes, little-endian), type (1 byte), payload.
		// Type 1: UTF-8 JSON. Type 2: JSON length (4 bytes), JSON, then mesh geometry.
		private const byte FrameJson = 1;
		private const byte FrameJsonAndMeshes = 2;

		// Record: instanceId, meshId, carIndex, blend (int32), flags (byte), position (3 double),
		// model matrix (16 float, then translation as 3 double), then the optional arrays
		// named by the flags. Read by OpenBVEMeshStore::ExpandInstances in Unreal.
		private static void PackInstances(IpcResponse response)
		{
			foreach (StaticObjectSnapshot snapshot in new[]
				{ response?.StaticObjects, response?.TrainObjects, response?.DynamicObjects })
			{
				if (snapshot?.Instances == null || snapshot.Instances.Count == 0)
				{
					continue;
				}

				MemoryStream stream = new MemoryStream(snapshot.Instances.Count * 140);
				BinaryWriter writer = new BinaryWriter(stream);
				writer.Write(snapshot.Instances.Count);
				foreach (StaticObjectInstanceData instance in snapshot.Instances)
				{
					int flags = (instance.IsInterior ? 1 : 0) |
						(instance.AnimatedRotationMatrix?.Length == 16 ? 2 : 0) |
						(instance.AnimatedRotationXMatrix?.Length == 16 ? 4 : 0) |
						(instance.AnimatedRotationXDirection?.Length == 3 ? 8 : 0) |
						(instance.TextureOffset?.Length == 2 ? 16 : 0);
					writer.Write(instance.InstanceId);
					writer.Write(instance.MeshId);
					writer.Write(instance.CarIndex);
					writer.Write(instance.DaytimeNighttimeBlend);
					writer.Write((byte)flags);
					WriteDoubles(writer, instance.WorldPosition, 0, 3);
					for (int i = 0; i < 16; i++)
					{
						writer.Write((float)instance.ModelMatrix[i]);
					}

					// World translation needs more precision than a float has.
					WriteDoubles(writer, instance.ModelMatrix, 12, 3);
					if ((flags & 2) != 0) WriteDoubles(writer, instance.AnimatedRotationMatrix, 0, 16);
					if ((flags & 4) != 0) WriteDoubles(writer, instance.AnimatedRotationXMatrix, 0, 16);
					if ((flags & 8) != 0) WriteDoubles(writer, instance.AnimatedRotationXDirection, 0, 3);
					if ((flags & 16) != 0) WriteDoubles(writer, instance.TextureOffset, 0, 2);
				}

				snapshot.InstanceData = Convert.ToBase64String(stream.GetBuffer(), 0, (int)stream.Length);
				snapshot.Instances = new List<StaticObjectInstanceData>();
			}
		}

		private static void WriteDoubles(BinaryWriter writer, double[] values, int first, int count)
		{
			for (int i = first; i < first + count; i++)
			{
				writer.Write(values[i]);
			}
		}

		private static void WriteFrame(Stream stream, byte[] text, IpcResponse response)
		{
			double ignoredMeshBuildMs;
			int ignoredMeshBytes;
			WriteFrame(stream, text, response, out ignoredMeshBuildMs, out ignoredMeshBytes);
		}

		private static void WriteFrame(Stream stream, byte[] text, IpcResponse response,
			out double meshBuildMs, out int meshBytes)
		{
			var meshTimer = System.Diagnostics.Stopwatch.StartNew();
			byte[] meshes = BuildMeshSection(response);
			meshTimer.Stop();
			meshBuildMs = meshTimer.Elapsed.TotalMilliseconds;
			meshBytes = meshes == null ? 0 : meshes.Length;
			int length = meshes == null ? text.Length : 4 + text.Length + meshes.Length;

			// BinaryWriter writes little-endian. Buffer the small header parts together.
			MemoryStream header = new MemoryStream(9);
			BinaryWriter writer = new BinaryWriter(header);
			writer.Write(length);
			writer.Write(meshes == null ? FrameJson : FrameJsonAndMeshes);
			if (meshes != null)
			{
				writer.Write(text.Length);
			}

			header.WriteTo(stream);
			stream.Write(text, 0, text.Length);
			if (meshes != null)
			{
				stream.Write(meshes, 0, meshes.Length);
			}

			stream.Flush();
		}

		// Mesh count, then for each: meshId, byte length, geometry. Floats and ints are 4 bytes.
		private static byte[] BuildMeshSection(IpcResponse response)
		{
			List<StaticMeshData> meshes = new List<StaticMeshData>();
			foreach (StaticObjectSnapshot snapshot in new[]
				{ response?.StaticObjects, response?.TrainObjects, response?.DynamicObjects })
			{
				if (snapshot?.MeshDefinitions != null)
				{
					meshes.AddRange(snapshot.MeshDefinitions);
				}
			}

			if (meshes.Count == 0)
			{
				return null;
			}

			MemoryStream stream = new MemoryStream();
			BinaryWriter writer = new BinaryWriter(stream);
			writer.Write(meshes.Count);
			foreach (StaticMeshData mesh in meshes)
			{
				writer.Write(mesh.MeshId);
				long lengthPosition = stream.Position;
				writer.Write(0); // patched below

				writer.Write(mesh.Vertices.Count);
				foreach (double[] vertex in mesh.Vertices)
				{
					// x, y, z, u, v
					for (int i = 0; i < 5; i++)
					{
						writer.Write((float)vertex[i]);
					}
				}

				writer.Write(mesh.Faces.Count);
				foreach (StaticFaceData face in mesh.Faces)
				{
					writer.Write(face.MaterialIndex);
					writer.Write(face.Flags);
					writer.Write(face.Vertices.Count);
					foreach (StaticFaceVertexData corner in face.Vertices)
					{
						writer.Write(corner.Index);
						writer.Write((float)corner.Normal[0]);
						writer.Write((float)corner.Normal[1]);
						writer.Write((float)corner.Normal[2]);
					}
				}

				long end = stream.Position;
				stream.Position = lengthPosition;
				writer.Write((int)(end - lengthPosition - 4));
				stream.Position = end;
			}

			return stream.ToArray();
		}

		private static byte[] Serialize<T>(T value)
		{
			DataContractJsonSerializer serializer = SerializerCache<T>.Get();

			using (MemoryStream stream = new MemoryStream())
			{
				serializer.WriteObject(stream, value);
				return stream.ToArray();
			}
		}

		// IPC requests and responses are processed on several dedicated threads.
		// Keep one serializer per type per thread rather than sharing an instance
		// across threads, as DataContractJsonSerializer is not guaranteed thread-safe.
		private static class SerializerCache<T>
		{
			[ThreadStatic]
			private static DataContractJsonSerializer serializer;

			internal static DataContractJsonSerializer Get()
			{
				if (serializer == null)
				{
					serializer = new DataContractJsonSerializer(typeof(T));
				}

				return serializer;
			}
		}

		private static TextureExportData GetExportedTexture(string textureId)
		{
			if (string.IsNullOrEmpty(textureId))
			{
				return null;
			}

			lock (TextureLock)
			{
				TextureExportData texture;

				if (ExportedTextures.TryGetValue(
					textureId,
					out texture))
				{
					return texture;
				}
			}

			return null;
		}



		private static bool TryParseControlCommand(
			string name,
			out Translations.Command command)
		{
			Console.WriteLine(
				"[IPC] Received control command: [" + name + "]");

			switch (name)
			{
				case "PowerIncrease":
					command = Translations.Command.PowerIncrease;
					return true;

				case "PowerDecrease":
					command = Translations.Command.PowerDecrease;
					return true;

				case "BrakeIncrease":
					command = Translations.Command.BrakeIncrease;
					return true;

				case "BrakeDecrease":
					command = Translations.Command.BrakeDecrease;
					return true;

				case "BrakeEmergency":
					command = Translations.Command.BrakeEmergency;
					return true;

				case "ReverserForward":
					command = Translations.Command.ReverserForward;
					return true;

				case "ReverserBackward":
					command = Translations.Command.ReverserBackward;
					return true;

				case "SinglePower":
					command = Translations.Command.SinglePower;
					return true;

				case "SingleNeutral":
					command = Translations.Command.SingleNeutral;
					return true;

				case "SingleBrake":
					command = Translations.Command.SingleBrake;
					return true;

				case "SingleEmergency":
					command = Translations.Command.SingleEmergency;
					return true;

				default:
					command = Translations.Command.None;

					Console.WriteLine(
						"[IPC] Unsupported command reached parser: [" +
						name + "]");

					return false;
			}
		}




	}
}
