using System.Diagnostics;
using System.Runtime.InteropServices;
using static Csharpc.Llvm.Native;

namespace Csharpc.Llvm;

/// <summary>PS3 SDK LP64 uses compact function descriptors, unlike LLVM's ELFv1.
/// All object emission uses the same embedded, fail-closed converter.</summary>
internal static class Ppc64Ps3Abi
{
    internal static string SdkRoot => Environment.GetEnvironmentVariable("PS3DK") is { Length: > 0 } root
        ? Path.GetFullPath(root)
        : throw new InvalidOperationException("PS3 final linking requires PS3DK pointing to the audited PS3 SDK");

    internal static string SdkTool(string name, bool ppu = true)
    {
        var path = Path.Combine(SdkRoot, ppu ? "ppu/bin" : "bin",
            (ppu ? "powerpc64-ps3-elf-" : "") + name + (OperatingSystem.IsWindows() ? ".exe" : ""));
        if (!File.Exists(path)) throw new FileNotFoundException($"PS3 SDK tool not found: {path}");
        return path;
    }

    /// <summary>IR instructions per code section, well below the ±32 MB a relative branch reaches.</summary>
    private const int TextSectionInstructions = 64_000;

    /// <summary>
    /// ld inserts long-branch stubs only between input sections, so a single .text past the
    /// R_PPC64_REL24 range cannot link. Functions without an explicit section are grouped, in module
    /// order, into .text.csharpc.N sections the default linker script still places in .text.
    /// </summary>
    internal static void PrepareObjectEmission(LLVMModuleRef module)
    {
        // Keep switch lowering within the control flow the descriptor converter can prove.
        const string attribute = "no-jump-tables";
        const string enabled = "true";
        var noJumpTables = LLVMCreateStringAttribute(LLVMGetModuleContext(module), attribute, (uint)attribute.Length, enabled, (uint)enabled.Length);
        var group = 0;
        var instructions = 0;
        for (var fn = LLVMGetFirstFunction(module); !fn.IsNull; fn = LLVMGetNextFunction(fn))
        {
            if (LLVMIsDeclaration(fn) != 0)
                continue;
            LLVMAddAttributeAtIndex(fn, uint.MaxValue /* LLVMAttributeFunctionIndex */, noJumpTables);
            if (LLVMGetSection(fn) is var section && section != 0 && Marshal.PtrToStringUTF8(section) is { Length: > 0 })
                continue;
            if (instructions >= TextSectionInstructions)
            {
                group++;
                instructions = 0;
            }
            for (var bb = LLVMGetFirstBasicBlock(fn); !bb.IsNull; bb = LLVMGetNextBasicBlock(bb))
                for (var inst = LLVMGetFirstInstruction(bb); !inst.IsNull; inst = LLVMGetNextInstruction(inst))
                    instructions++;
            LLVMSetSection(fn, ".text.csharpc." + group);
        }
    }

    internal static void Emit(string path, Action<string> emitRaw)
    {
        var fullPath = Path.GetFullPath(path);
        // Stage beside the destination, so publication is atomic even across volumes.
        var directory = Directory.CreateTempSubdirectory("csharpc-ps3-abi-");
        var raw = Path.Combine(directory.FullName, "llvm.o");
        var compact = fullPath + "." + Guid.NewGuid().ToString("N") + ".tmp";
        try
        {
            emitRaw(raw);
            Rewrite(raw, compact, directory.FullName);
            File.Move(compact, fullPath, overwrite: true);
        }
        catch (InvalidOperationException) when (File.Exists(raw) && Environment.GetEnvironmentVariable("CSHARPC_PS3_KEEP_REJECTED") == "1")
        {
            // Preserve the unconverted LLVM input only on explicit diagnostic
            // request. Never publish it as a valid compact PS3 object.
            var rejected = fullPath + ".llvm-rejected-" + Guid.NewGuid().ToString("N") + ".o";
            File.Copy(raw, rejected, overwrite: false);
            Console.Error.WriteLine($"csharpc: preserved rejected LLVM ABI input at {rejected}");
            throw;
        }
        finally
        {
            File.Delete(compact);
            directory.Delete(recursive: true);
        }
    }

    internal static void Rewrite(string raw, string compact, string workDir, bool sdkSetjmp = false)
    {
        var script = ExtractScript("Csharpc.Ppc64Ps3Abi.Rewriter", "rewrite.py", workDir);
        Run(Python, ["-I", "-B", script, raw, compact, .. sdkSetjmp ? new[] { "--sdk-setjmp" } : Array.Empty<string>()], workDir);
        if (!File.Exists(compact)) throw new InvalidOperationException("PS3 ABI converter returned no object");
    }

    /// <summary>
    /// sprxlinker restores the TOC only after direct calls into .sceStub.text; past the
    /// R_PPC64_REL24 range ld routes import calls through long-branch stubs it does not follow.
    /// </summary>
    internal static void RestoreImportToc(string guest, string workDir)
        => Run(Python, ["-I", "-B", ExtractScript("Csharpc.Ppc64Ps3Abi.StubToc", "stub_toc.py", workDir), guest], workDir);

    private static string Python => Environment.GetEnvironmentVariable("CSHARPC_PS3_PYTHON")
        ?? (OperatingSystem.IsWindows() ? "python" : "python3");

    private static string ExtractScript(string resourceName, string fileName, string workDir)
    {
        var script = Path.Combine(workDir, fileName);
        using var resource = typeof(Ppc64Ps3Abi).Assembly.GetManifestResourceStream(resourceName)
            ?? throw new InvalidOperationException($"embedded PS3 ABI tool {fileName} missing");
        using var file = File.Create(script);
        resource.CopyTo(file);
        return script;
    }

    internal static string Run(string tool, string[] args, string? workDir = null)
    {
        var psi = new ProcessStartInfo(tool) { RedirectStandardOutput = true, RedirectStandardError = true, UseShellExecute = false };
        if (workDir is not null) psi.WorkingDirectory = workDir;
        foreach (var arg in args) psi.ArgumentList.Add(arg);
        Process started;
        try { started = Process.Start(psi) ?? throw new InvalidOperationException($"could not start '{tool}'"); }
        catch (System.ComponentModel.Win32Exception e)
        {
            throw new InvalidOperationException($"could not start PS3 ABI tool '{tool}': {e.Message}", e);
        }
        using var process = started;
        var stderr = process.StandardError.ReadToEndAsync();
        var stdout = process.StandardOutput.ReadToEndAsync();
        process.WaitForExit();
        var output = stdout.GetAwaiter().GetResult();
        var errors = stderr.GetAwaiter().GetResult();
        if (process.ExitCode != 0)
            throw new InvalidOperationException($"PS3 ABI tool '{tool}' failed ({process.ExitCode}):\n{output}{errors}");
        return output;
    }
}
