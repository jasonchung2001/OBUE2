
using System;
using System.Threading;

using OpenBVESimulationHost.Simulation;
using OpenBVESimulationHost.Transport;

namespace OpenBVESimulationHost
{
    internal static class Program
    {
        private static void Main(string[] args)
        {
            string pipeName = args.Length > 0
                ? args[0]
                : "OpenBVE.Unreal";

            using (var shutdown = new CancellationTokenSource())
            {
                Console.CancelKeyPress += (sender, eventArgs) =>
                {
                    eventArgs.Cancel = true;
                    shutdown.Cancel();
                };

                Console.WriteLine(
                    "OpenBVE Migration Host - Milestone 3");

                Console.WriteLine(
                    "OpenBVE pipe: OpenBVE.Simulation");

                Console.WriteLine(
                    "Unreal pipe: " + pipeName);

                using (var adapter = new OpenBveSimulationAdapter())
                {
                    var host = new NamedPipeHost(
                        pipeName,
                        adapter);

                    // A second, independent channel carries only getState.
                    var stateThread = new Thread(() =>
                    {
                        using (var stateAdapter = new OpenBveSimulationAdapter("OpenBVE.Simulation.State"))
                        {
                            new NamedPipeHost(pipeName + ".State", stateAdapter).Run(shutdown.Token);
                        }
                    });
                    stateThread.IsBackground = true;
                    stateThread.Start();

                    // Scenery animation has its own channel too.
                    var dynamicThread = new Thread(() =>
                    {
                        using (var dynamicAdapter = new OpenBveSimulationAdapter("OpenBVE.Simulation.Dynamic"))
                        {
                            new NamedPipeHost(pipeName + ".Dynamic", dynamicAdapter).Run(shutdown.Token);
                        }
                    });
                    dynamicThread.IsBackground = true;
                    dynamicThread.Start();

                    // So does the player's train snapshot.
                    var trainThread = new Thread(() =>
                    {
                        using (var trainAdapter = new OpenBveSimulationAdapter("OpenBVE.Simulation.Train"))
                        {
                            new NamedPipeHost(pipeName + ".Train", trainAdapter).Run(shutdown.Token);
                        }
                    });
                    trainThread.IsBackground = true;
                    trainThread.Start();

                    // The player's animated interior/cab objects use a separate
                    // OpenBVE channel so cab snapshots cannot block train updates.
                    var cabThread = new Thread(() =>
                    {
                        using (var cabAdapter = new OpenBveSimulationAdapter("OpenBVE.Simulation.Cab"))
                        {
                            new NamedPipeHost(pipeName + ".Cab", cabAdapter).Run(shutdown.Token);
                        }
                    });
                    cabThread.IsBackground = true;
                    cabThread.Start();

                    // Other AI trains and Track Following Objects publish their
                    // live car transforms on a dedicated channel.
                    var othersThread = new Thread(() =>
                    {
                        using (var othersAdapter = new OpenBveSimulationAdapter("OpenBVE.Simulation.Others"))
                        {
                            new NamedPipeHost(pipeName + ".Others", othersAdapter).Run(shutdown.Token);
                        }
                    });
                    othersThread.IsBackground = true;
                    othersThread.Start();

                    // TFO object geometry and instances are published separately
                    // from ordinary animated scenery.
                    var tfoThread = new Thread(() =>
                    {
                        using (var tfoAdapter = new OpenBveSimulationAdapter("OpenBVE.Simulation.TFO"))
                        {
                            new NamedPipeHost(pipeName + ".TFO", tfoAdapter).Run(shutdown.Token);
                        }
                    });
                    tfoThread.IsBackground = true;
                    tfoThread.Start();

                    host.Run(shutdown.Token);
                }
            }

            Console.WriteLine("Migration host terminated.");
        }
    }
}
