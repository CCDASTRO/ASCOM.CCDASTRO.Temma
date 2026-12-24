using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Threading;
using System.Threading.Tasks;
using ASCOM.CCDASTROTemma.Telescope;

internal static class ManualMotionTests
{
    private sealed class Mount
    {
        internal readonly List<string> Commands = new List<string>();
        internal readonly List<string> Trace = new List<string>();
        internal readonly Stopwatch Clock = Stopwatch.StartNew();
        private long lastMotion;
        private bool moving;

        internal void Send(string command)
        {
            lock (Commands)
            {
                Commands.Add(command);
                moving = command != "M@";
                lastMotion = Clock.ElapsedMilliseconds;
            }
        }

        internal bool Moving
        {
            get { lock (Commands) return moving && Clock.ElapsedMilliseconds - lastMotion < 2000; }
        }

        internal int Count { get { lock (Commands) return Commands.Count; } }
        internal string Last { get { lock (Commands) return Commands[Commands.Count - 1]; } }
        internal void Log(string message) { lock (Trace) Trace.Add(message); }
    }

    private static void Assert(bool expected, string message)
    {
        if (!expected) throw new Exception(message);
    }

    private static void TestWatchdogAndAxisStop()
    {
        var controller = new ManualMotion();
        var mount = new Mount();
        object ra = new object();
        object dec = new object();
        mount.Send("MB");
        Thread.Sleep(2050);
        Assert(!mount.Moving, "A one-shot directional command should expire.");
        controller.SetAxis(ra, true, 'B', mount.Send, mount.Log);
        controller.SetAxis(dec, false, 'H', mount.Send, mount.Log);
        Assert(mount.Last == "MJ", "RA and DEC should be combined.");
        Thread.Sleep(2200);
        Assert(mount.Moving && mount.Count >= 6, "The 500 ms refresh did not keep motion alive.");
        lock (controller.Gate)
        {
            int before = mount.Count;
            try
            {
                controller.SetAxis(ra, true, 'E', mount.Send, mount.Log);
                throw new Exception("Mixed speed should be refused.");
            }
            catch (InvalidOperationException) { }
            Assert(mount.Count == before && mount.Last == "MJ", "Mixed speed changed the active motion.");
            controller.SetAxis(ra, true, '@', mount.Send, mount.Log);
            Assert(mount.Commands[before] == "M@" && mount.Last == "MH", "Zero RA did not preserve DEC.");
            int partialStop = mount.Count;
            controller.SetAxis(ra, true, '@', mount.Send, mount.Log);
            Assert(mount.Count == partialStop, "Zero on an inactive axis sent a stop.");
            controller.Cancel(ra, mount.Send, mount.Log, "unrelated client disconnected");
            Assert(mount.Count == partialStop && controller.Active, "Unrelated disconnect stopped motion.");
            controller.Cancel(dec, mount.Send, mount.Log, "owner disconnect");
        }
        int stopped = mount.Count;
        Thread.Sleep(650);
        Assert(!controller.Active && mount.Last == "M@" && mount.Count == stopped, "Motion restarted after cancellation.");
    }

    private static void TestInFlightRefreshAndRestart()
    {
        var controller = new ManualMotion(20);
        var mount = new Mount();
        using (var entered = new ManualResetEventSlim())
        using (var release = new ManualResetEventSlim())
        {
            int writes = 0;
            Action<string> send = command =>
            {
                if (Interlocked.Increment(ref writes) == 2)
                {
                    entered.Set();
                    if (!release.Wait(4000)) throw new TimeoutException();
                }
                mount.Send(command);
            };
            controller.SetAxis(thisOwner, true, 'B', send, mount.Log);
            try
            {
                Assert(entered.Wait(4000), "Refresh did not enter the serial write.");
                var cancel = Task.Run(() => controller.Cancel(null, send, mount.Log, "abort"));
                Assert(!cancel.Wait(50), "Cancellation overtook the in-flight serial write.");
                release.Set();
                Assert(cancel.Wait(4000), "Cancellation did not finish.");
                int stopped = mount.Count;
                Thread.Sleep(100);
                Assert(mount.Count == stopped && mount.Last == "M@", "A queued refresh followed the stop.");
                controller.SetAxis(thisOwner, true, 'E', mount.Send, mount.Log);
                Assert(SpinWait.SpinUntil(() => mount.Count >= stopped + 2, 4000), "New motion did not refresh.");
                Assert(mount.Last == "ME", "A stale worker sent the old direction.");
                controller.Cancel(null, mount.Send, mount.Log, "park");
            }
            finally { release.Set(); }
        }
    }

    private static readonly object thisOwner = new object();

    private static void TestFailedRefresh()
    {
        var controller = new ManualMotion(20);
        var mount = new Mount();
        int writes = 0;
        controller.SetAxis(thisOwner, false, 'P', command =>
        {
            if (Interlocked.Increment(ref writes) == 2) throw new System.IO.IOException("injected failure");
            mount.Send(command);
        }, mount.Log);
        Assert(SpinWait.SpinUntil(() => !controller.Active, 4000), "A failing worker kept motion active.");
        Assert(mount.Last == "M@", "A failed refresh did not attempt an explicit stop.");
        Assert(mount.Trace.Exists(line => line.Contains("injected failure")), "Refresh failure was not traced.");
        int stopped = mount.Count;
        Thread.Sleep(100);
        Assert(mount.Count == stopped, "The failed worker continued writing.");
    }

    private static void Main()
    {
        TestWatchdogAndAxisStop();
        TestInFlightRefreshAndRestart();
        TestFailedRefresh();
        Console.WriteLine("Manual motion regressions passed.");
    }
}
