#if !CSHARPC_TARGET_WINDOWS
using System;
using System.Runtime.InteropServices;
using System.Threading;

namespace CsharpcCoreLib
{
    // shortcut: POSIX has no Windows overlapped handles; add a native async file backend before enabling async FileStream.
    internal sealed unsafe class UpstreamPosixThreadPoolBoundHandle : IDisposable
    {
        public static UpstreamPosixThreadPoolBoundHandle BindHandle(SafeHandle handle)
        {
            throw new PlatformNotSupportedException("ThreadPoolBoundHandle is Windows overlapped I/O and is unavailable on this target.");
        }

        public void Dispose() { }

        public void FreeNativeOverlapped(NativeOverlapped* overlapped)
        {
            throw new PlatformNotSupportedException("Native overlapped I/O is unavailable on this target.");
        }
    }
}
#endif
