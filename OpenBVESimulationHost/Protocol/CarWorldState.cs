using System.Runtime.Serialization;

namespace OpenBVESimulationHost.Protocol
{
    [DataContract]
    public sealed class CarWorldState
    {
        [DataMember(Name = "length", Order = 1)] public double Length { get; set; }
        [DataMember(Name = "height", Order = 2)] public double Height { get; set; }
        [DataMember(Name = "width", Order = 3)] public double Width { get; set; }
        // These two names are intentionally PascalCase: the current Unreal parser
        // reads Index and TrackPosition using those exact keys.
        [DataMember(Name = "Index", Order = 4)] public int Index { get; set; }
        [DataMember(Name = "TrackPosition", Order = 5)] public double TrackPosition { get; set; }
        [DataMember(Name = "worldX", Order = 6)] public double WorldX { get; set; }
        [DataMember(Name = "worldY", Order = 7)] public double WorldY { get; set; }
        [DataMember(Name = "worldZ", Order = 8)] public double WorldZ { get; set; }
        [DataMember(Name = "directionX", Order = 9)] public double DirectionX { get; set; }
        [DataMember(Name = "directionY", Order = 10)] public double DirectionY { get; set; }
        [DataMember(Name = "directionZ", Order = 11)] public double DirectionZ { get; set; }
        [DataMember(Name = "upX", Order = 12)] public double UpX { get; set; }
        [DataMember(Name = "upY", Order = 13)] public double UpY { get; set; }
        [DataMember(Name = "upZ", Order = 14)] public double UpZ { get; set; }
        [DataMember(Name = "SideX", Order = 15)] public double SideX { get; set; }
        [DataMember(Name = "SideY", Order = 16)] public double SideY { get; set; }
        [DataMember(Name = "SideZ", Order = 17)] public double SideZ { get; set; }
    }
}