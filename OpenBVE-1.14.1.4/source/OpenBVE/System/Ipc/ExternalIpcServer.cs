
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
					if (job.Request != null && (job.Request.Type == "getTFOObjectSnapshot" ||
						handlerTimer.Elapsed.TotalMilliseconds >= 50.0 || queueWaitMs >= 50.0))
					{
						LogTFOIpc("Main-thread job timing | Type=" + job.Request.Type +
							" | Seq=" + job.Sequence +
							" | QueueWaitMs=" + queueWaitMs.ToString("F1") +
							" | HandlerMs=" + handlerTimer.Elapsed.TotalMilliseconds.ToString("F1") +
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
							System.Diagnostics.Stopwatch deserializeTimer =
	System.Diagnostics.Stopwatch.StartNew();

							IpcRequest request = Deserialize<IpcRequest>(line);

							double deserializeMs = deserializeTimer.Elapsed.TotalMilliseconds;

							bool measureSnapshot =
								request != null &&
								(request.Type == "getStaticObjectSnapshot" ||
								 request.Type == "getTrainObjectSnapshot" ||
								 request.Type == "getDynamicObjectSnapshot" ||
								 request.Type == "getCabObjectSnapshot" ||
								 request.Type == "getTFOObjectSnapshot");

							System.Diagnostics.Stopwatch handleTimer =
								System.Diagnostics.Stopwatch.StartNew();

							IpcResponse response = Dispatch(request);

							double handleMs = handleTimer.Elapsed.TotalMilliseconds;

							System.Diagnostics.Stopwatch serializeTimer =
								System.Diagnostics.Stopwatch.StartNew();

							PackInstances(response);
							string responseJson = Serialize(response);

							double serializeMs = serializeTimer.Elapsed.TotalMilliseconds;

							System.Diagnostics.Stopwatch writeTimer =
								System.Diagnostics.Stopwatch.StartNew();


							// Existing response transmission
							WriteFrame(pipe, responseJson, response);
							

							double writeMs = writeTimer.Elapsed.TotalMilliseconds;

							if (measureSnapshot)
							{
								Console.WriteLine(
									"[IPC PERF] {0} | Deserialize: {1:F1} ms | " +
									"Handle/Build: {2:F1} ms | Serialize: {3:F1} ms | " +
									"Pipe write: {4:F1} ms | JSON: {5} characters",
									request.Type,
									deserializeMs,
									handleMs,
									serializeMs,
									writeMs,
									responseJson.Length);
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