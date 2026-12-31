using OpenBVESimulationHost.Protocol;

namespace OpenBVESimulationHost.Simulation
{
    // Keeps IPC independent from OpenBVE's internal types.
    public interface ISimulationAdapter
    {
        /// <summary>Drops the OpenBVE link so that mesh definitions are sent again.</summary>
        void ResetConnection();

        string ReadRawSnapshot(string requestType);

        long SessionGeneration { get; }
        void Apply(SimulationCommand command);
        SimulationState ReadState(long sequence);
        StaticObjectSnapshot ReadStaticObjectSnapshot();
        StaticObjectSnapshot ReadTrainObjectSnapshot();
        StaticObjectSnapshot ReadDynamicObjectSnapshot();
        StaticObjectSnapshot ReadTFOObjectSnapshot();
        TextureData ReadTexture(
    string textureId,
    bool includePixels = false);
    }
}
