using System.Diagnostics;
using System.Text;

namespace KernelFlirt.UI.Services.Decompiler;

/// <summary>
/// Result of an external process run.
/// </summary>
public sealed record ProcessResult(int ExitCode, string StdOut, string StdErr, bool TimedOut, bool Cancelled);

/// <summary>
/// Runs an external tool and reads stdout and stderr at the same time,
/// so neither pipe can fill up and block the child. The timeout and the
/// cancellation token both kill the whole process tree.
/// </summary>
public static class ProcessRunner
{
    public static async Task<ProcessResult> RunAsync(
        ProcessStartInfo psi, TimeSpan timeout, CancellationToken ct)
    {
        psi.UseShellExecute = false;
        psi.RedirectStandardOutput = true;
        psi.RedirectStandardError = true;
        psi.CreateNoWindow = true;
        psi.StandardOutputEncoding = Encoding.UTF8;
        psi.StandardErrorEncoding = Encoding.UTF8;

        using var proc = new Process { StartInfo = psi, EnableRaisingEvents = true };
        var stdout = new StringBuilder();
        var stderr = new StringBuilder();
        var outDone = new TaskCompletionSource(TaskCreationOptions.RunContinuationsAsynchronously);
        var errDone = new TaskCompletionSource(TaskCreationOptions.RunContinuationsAsynchronously);

        proc.OutputDataReceived += (_, e) =>
        {
            if (e.Data == null) outDone.TrySetResult();
            else lock (stdout) stdout.AppendLine(e.Data);
        };
        proc.ErrorDataReceived += (_, e) =>
        {
            if (e.Data == null) errDone.TrySetResult();
            else lock (stderr) stderr.AppendLine(e.Data);
        };

        if (!proc.Start())
            return new ProcessResult(-1, "", "Failed to start process", false, false);

        proc.BeginOutputReadLine();
        proc.BeginErrorReadLine();

        bool timedOut = false, cancelled = false;
        using (var timeoutCts = CancellationTokenSource.CreateLinkedTokenSource(ct))
        {
            if (timeout > TimeSpan.Zero) timeoutCts.CancelAfter(timeout);
            try
            {
                await proc.WaitForExitAsync(timeoutCts.Token).ConfigureAwait(false);
            }
            catch (OperationCanceledException)
            {
                if (ct.IsCancellationRequested) cancelled = true;
                else timedOut = true;
                try { proc.Kill(entireProcessTree: true); } catch { }
                try { proc.WaitForExit(5000); } catch { }
            }
        }

        // Let the async readers drain whatever is left in the pipes.
        await Task.WhenAny(Task.WhenAll(outDone.Task, errDone.Task), Task.Delay(2000)).ConfigureAwait(false);

        int exit;
        try { exit = proc.HasExited ? proc.ExitCode : -1; } catch { exit = -1; }
        string o, e2;
        lock (stdout) o = stdout.ToString();
        lock (stderr) e2 = stderr.ToString();
        return new ProcessResult(exit, o, e2, timedOut, cancelled);
    }
}
