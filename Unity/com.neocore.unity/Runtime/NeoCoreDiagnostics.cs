using System;
using AOT;

namespace NeoCore.Unity
{
    public static class Diagnostics
    {
        private static Action<string> printSink;
        private static Action<string> errorSink;
        private static readonly Native.LogCallback callback=OnLog;
        private static bool installed;
        [UnityEngine.RuntimeInitializeOnLoadMethod(UnityEngine.RuntimeInitializeLoadType.SubsystemRegistration)]
        private static void ResetSubsystem()
        {
            try { Resources.DisposeAll(); }
            finally { ClearLogSink(); }
        }

        // 작업 스레드가 동시에 호출할 수 있다. Unity API는 메인 스레드로 전달한 뒤 호출한다.
        // 프로세스 공용 설정이므로 모든 작업이 끝난 뒤에만 교체하거나 해제한다.
        public static void SetLogSink(Action<string> print, Action<string> error)
        {
            Native.CheckVersion();
            if(Native.NcSetLogHandler(callback,IntPtr.Zero,null)==0) throw new InvalidOperationException("Could not install log sink");
            printSink=print; errorSink=error; installed=true;
        }
        public static void ClearLogSink()
        {
            if(installed) Native.NcSetLogHandler(null,IntPtr.Zero,null);
            installed=false; printSink=null; errorSink=null;
        }
        [MonoPInvokeCallback(typeof(Native.LogCallback))]
        private static void OnLog(IntPtr user, int error, IntPtr text, uint length)
        {
            try { (error!=0?errorSink:printSink)?.Invoke(Result.ReadUtf8(text,length)); }
            catch { }
        }
    }
}
