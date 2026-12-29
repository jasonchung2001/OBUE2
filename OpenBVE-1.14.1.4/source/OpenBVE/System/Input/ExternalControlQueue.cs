using System;
using System.Collections.Generic;
using System.Linq;
using System.Text;
using System.Threading.Tasks;
using System.Collections.Concurrent;
using OpenBveApi.Interface;

namespace OpenBve
{
	internal static class ExternalControlQueue
	{
		private static readonly ConcurrentQueue<Control> Commands =
			new ConcurrentQueue<Control>();

		public static void Enqueue(
			Translations.Command command,
			bool pressed)
		{
			Control control = new Control
			{
				Command = command,
				InheritedType = Translations.CommandType.Digital,
				DigitalState = pressed
					? DigitalControlState.Pressed
					: DigitalControlState.Released
			};

			Commands.Enqueue(control);
		}

		public static bool TryDequeue(out Control control)
		{
			return Commands.TryDequeue(out control);
		}
	}
}

