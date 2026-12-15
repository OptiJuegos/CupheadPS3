// Exception stack traces are snapshots of the sites recorded by the runtime's unwinder.
#nullable disable
using System;
using System.Diagnostics;
using System.Runtime.InteropServices;

namespace CsharpcCoreLib
{
    [Shadows("System.Diagnostics.StackTrace")]
    public class StackTraceImpl
    {
        private static NotSupportedException NotSupported() =>
            new NotSupportedException("Capturing the current stack is not supported by csharpc yet.");

        private readonly StackFrame[] _frames;

        [DllImport("__Internal", EntryPoint = "csrt_trace_snapshot_count")]
        private static extern int SnapshotCount(nint snapshot);

        [DllImport("__Internal", EntryPoint = "csrt_trace_snapshot_site")]
        private static extern nint SnapshotSite(nint snapshot, int index);

        public StackTraceImpl() => throw NotSupported();
        public StackTraceImpl(bool fNeedFileInfo) => throw NotSupported();
        public StackTraceImpl(int skipFrames) => throw NotSupported();
        public StackTraceImpl(int skipFrames, bool fNeedFileInfo) => throw NotSupported();
        public StackTraceImpl(Exception e) : this(e, 0, false) { }
        public StackTraceImpl(Exception e, bool fNeedFileInfo) : this(e, 0, fNeedFileInfo) { }
        public StackTraceImpl(Exception e, int skipFrames) : this(e, skipFrames, false) { }
        public StackTraceImpl(Exception e, int skipFrames, bool fNeedFileInfo)
        {
            if (e == null) throw new ArgumentNullException(nameof(e));
            if (skipFrames < 0) throw new ArgumentOutOfRangeException(nameof(skipFrames));
            object snapshot = CoreIntrinsics.CaptureStackTrace(e);
            int count = SnapshotCount(CoreIntrinsics.ObjectToPointer(snapshot));
            var frames = new System.Collections.Generic.List<StackFrame>();
            for (int i = 0; i < count; i++)
            {
                nint site = SnapshotSite(CoreIntrinsics.ObjectToPointer(snapshot), i);
                // Previous-location markers are text separators, not StackFrame objects.
                if (site == 0) continue;
                if (skipFrames > 0) { skipFrames--; continue; }
                frames.Add((StackFrame)(object)new StackFrameImpl(site, fNeedFileInfo));
            }
            _frames = frames.ToArray();
        }

        public virtual int FrameCount => _frames.Length;
        public virtual StackFrame GetFrame(int index) => (uint)index < (uint)_frames.Length ? _frames[index] : null;
        public virtual StackFrame[] GetFrames() => (StackFrame[])_frames.Clone();
    }
}
