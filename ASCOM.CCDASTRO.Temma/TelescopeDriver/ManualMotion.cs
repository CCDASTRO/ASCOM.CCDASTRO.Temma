using System;
using System.Threading.Tasks;

namespace ASCOM.CCDASTROTemma.Telescope
{
    // One coordinator per physical serial connection, shared by all COM clients.
    internal sealed class ManualMotion
    {
        internal const int RefreshMilliseconds = 500;
        private readonly int interval;
        private AxisMotion ra;
        private AxisMotion dec;
        private object refresh;

        internal ManualMotion(int interval = RefreshMilliseconds) { this.interval = interval; }
        internal readonly object Gate = new object();

        internal bool Active
        {
            get { lock (Gate) return ra != null || dec != null; }
        }

        private sealed class AxisMotion
        {
            internal readonly object Owner;
            internal readonly char Bits;
            internal readonly Action<string> Send;
            internal readonly Action<string> Trace;

            internal AxisMotion(object owner, char bits, Action<string> send, Action<string> trace)
            {
                Owner = owner;
                Bits = bits;
                Send = send;
                Trace = trace;
            }
        }

        // Caller holds Gate from the connection/state checks through the write.
        internal void SetAxis(object owner, bool rightAscension, char bits, Action<string> send, Action<string> trace)
        {
            lock (Gate)
            {
                AxisMotion current = rightAscension ? ra : dec;
                if (bits == '@' && current == null) return;

                AxisMotion other = rightAscension ? dec : ra;
                if (bits != '@' && other != null && ((bits ^ other.Bits) & 1) != 0)
                    throw new System.InvalidOperationException("Temma uses one speed bit for both axes. Stop the other axis before selecting a different speed.");

                AxisMotion next = bits == '@' ? null : new AxisMotion(owner, bits, send, trace);
                if (rightAscension) ra = next;
                else dec = next;
                ApplyChange(send, trace, rightAscension ? "RA axis updated" : "DEC axis updated", bits == '@');
            }
        }

        internal void Cancel(object owner, Action<string> send, Action<string> trace, string reason)
        {
            lock (Gate)
            {
                bool stopRa = ra != null && (owner == null || ReferenceEquals(ra.Owner, owner));
                bool stopDec = dec != null && (owner == null || ReferenceEquals(dec.Owner, owner));
                if (!stopRa && !stopDec) return;
                if (stopRa) ra = null;
                if (stopDec) dec = null;
                ApplyChange(send, trace, reason, true);
            }
        }

        private void ApplyChange(Action<string> send, Action<string> trace, string reason, bool clearDirectionLatch)
        {
            if (ra == null && dec == null) refresh = null;
            try
            {
                if (clearDirectionLatch && (ra != null || dec != null))
                {
                    trace(reason + ": M@ clears the direction latch before restoring the remaining axis.");
                    send("M@");
                }
                Write(send, trace, reason);
            }
            catch
            {
                FailSafe(send, trace);
                throw;
            }

            if ((ra != null || dec != null) && refresh == null)
            {
                var worker = new object();
                refresh = worker;
                Task.Run(() => RefreshAsync(worker));
            }
        }

        private async Task RefreshAsync(object worker)
        {
            while (true)
            {
                await Task.Delay(interval).ConfigureAwait(false);
                lock (Gate)
                {
                    // The state check and serial write are atomic with cancellation.
                    if (!ReferenceEquals(refresh, worker)) return;
                    AxisMotion active = ra ?? dec;
                    try { Write(active.Send, active.Trace, "refresh"); }
                    catch (Exception ex)
                    {
                        active.Trace("Refresh failed: " + ex.Message);
                        FailSafe(active.Send, active.Trace);
                        return;
                    }
                }
            }
        }

        private void Write(Action<string> send, Action<string> trace, string reason)
        {
            int bits = '@' | (ra == null ? 0 : ra.Bits) | (dec == null ? 0 : dec.Bits);
            string command = "M" + (char)bits;
            trace(reason + ": " + command + " (RA=" + (ra == null ? "-" : ra.Bits.ToString()) +
                ", DEC=" + (dec == null ? "-" : dec.Bits.ToString()) + ")");
            send(command);
        }

        private void FailSafe(Action<string> send, Action<string> trace)
        {
            ra = null;
            dec = null;
            refresh = null;
            try { Write(send, trace, "fault stop"); }
            catch (Exception ex) { trace("Fault stop failed: " + ex.Message); }
        }
    }
}
