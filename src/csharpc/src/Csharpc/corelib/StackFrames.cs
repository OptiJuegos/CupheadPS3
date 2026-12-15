// A frame reads the immutable metadata of a captured exception site.
#nullable disable
using System;
using System.Reflection;
using System.Runtime.InteropServices;

namespace CsharpcCoreLib
{
    [Shadows("System.Diagnostics.StackFrame")]
    public class StackFrameImpl
    {
        private static NotSupportedException NotSupported() => new NotSupportedException("System.Diagnostics.StackFrame is not supported by csharpc yet.");

        private readonly nint _site;
        private readonly bool _fileInfo;

        internal StackFrameImpl(nint site, bool fileInfo) { _site = site; _fileInfo = fileInfo; }

        [DllImport("__Internal", EntryPoint = "csrt_trace_site_member")]
        private static extern nint SiteMember(nint site);
        [DllImport("__Internal", EntryPoint = "csrt_trace_site_constructor")]
        private static extern int SiteConstructor(nint site);
        [DllImport("__Internal", EntryPoint = "csrt_trace_site_il_offset")]
        private static extern int SiteILOffset(nint site);
        [DllImport("__Internal", EntryPoint = "csrt_trace_site_file")]
        private static extern nint SiteFile(nint site);
        [DllImport("__Internal", EntryPoint = "csrt_trace_site_line")]
        private static extern int SiteLine(nint site);

        public StackFrameImpl() => throw NotSupported();
        public StackFrameImpl(bool needFileInfo) => throw NotSupported();
        public StackFrameImpl(int skipFrames) => throw NotSupported();
        public StackFrameImpl(int skipFrames, bool needFileInfo) => throw NotSupported();

        public virtual MethodBase GetMethod()
        {
            nint member = SiteMember(_site);
            return member == 0 ? null : MemberRecords.MethodBase(member, SiteConstructor(_site) != 0);
        }
        public virtual string GetFileName()
        {
            nint file = _fileInfo ? SiteFile(_site) : 0;
            return Marshal.PtrToStringUTF8(file);
        }
        public virtual int GetFileLineNumber() => _fileInfo ? SiteLine(_site) : 0;
        public virtual int GetFileColumnNumber() => 0;
        public virtual int GetILOffset() => SiteILOffset(_site);
        public virtual int GetNativeOffset() => -1;
    }
}
