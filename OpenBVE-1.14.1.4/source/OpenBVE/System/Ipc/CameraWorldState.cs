using System.Runtime.Serialization;

namespace OpenBve
{
		[DataContract]
	internal sealed class CameraWorldState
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

}
