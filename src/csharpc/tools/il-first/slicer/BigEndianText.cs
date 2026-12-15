using Mono.Cecil;
using Mono.Cecil.Cil;

// The Unix x64 runtime pack has endian-dependent IL bodies, not just a target-dependent field.
// Forward whole scalar contracts where the packed algorithm cannot be recovered, and preserve
// the upstream Base64 and Unicode table algorithms by fixing the explicitly packed accesses.
static class BigEndianText
{
    const string Contract = "CsharpcCoreLib:CsharpcCoreLib.UpstreamEndianText::";

    public static void Configure(Cli cli)
    {
        void Forward(string type, string member, string target = null)
            => cli.Replace[type + "::" + member] = Contract + (target ?? member);

        foreach (string member in new[] { "GetIndexOfFirstNonAsciiByte", "GetIndexOfFirstNonAsciiChar", "NarrowUtf16ToAscii", "WidenAsciiToUtf16" })
            Forward("System.Text.Ascii", member);
        foreach (string member in new[] { "GetIndexOfFirstNonLatin1Char", "NarrowUtf16ToLatin1", "WidenLatin1ToUtf16" })
            Forward("System.Text.Latin1Utility", member);
        foreach (string member in new[] { "TranscodeToUtf16", "TranscodeToUtf8", "GetPointerToFirstInvalidByte" })
            Forward("System.Text.Unicode.Utf8Utility", member);
        Forward("System.Text.Unicode.Utf16Utility", "GetPointerToFirstInvalidChar");
        Forward("System.Buffers.Text.Base64Helper", "ConstructResult", "ConstructBase64Result");
    }

    public static void RewritePackedText(MethodDefinition source, MethodDefinition destination,
        Dictionary<Instruction, Instruction> map, ModuleDefinition module, Func<AssemblyNameReference, AssemblyNameReference> assembly)
    {
        var key = (source.DeclaringType.FullName, source.Name);
        if (key is ("System.Guid", "TryParseExactD" or "TryParseExactN"))
        {
            RewriteGuidParse(source, destination, map, module, assembly);
            return;
        }
        var type = module.TypeSystem;
        string member;
        TypeReference value;
        bool store;
        switch (key)
        {
            case ("System.Number", "ParseEightDigitsUnrolled"):
                member = "FromLittleEndian"; value = type.UInt64; store = false; break;
            case ("System.Globalization.CharUnicodeInfo", "GetCategoryCasingTableOffsetNoBoundsChecks" or "GetNumericGraphemeTableOffsetNoBoundsChecks"):
                member = "FromLittleEndian"; value = type.UInt16; store = false; break;
            case ("System.Globalization.CharUnicodeInfo", "GetNumericValueNoBoundsCheck"):
                member = "FromLittleEndian"; value = type.Double; store = false; break;
            case ("System.Globalization.CharUnicodeInfo", "ToUpper" or "ToLower") when source.Parameters.Count == 1:
                member = "FromLittleEndian";
                value = source.Parameters[0].ParameterType.MetadataType == MetadataType.Char ? type.Int16 : type.UInt16;
                store = false; break;
            case ("System.Buffers.Text.Base64Helper", "EncodeOneOptionallyPadTwo"):
                member = "WritePackedBase64Chars"; value = type.UInt32; store = true; break;
            case ("System.Buffers.Text.Base64Helper/Base64EncoderChar", "EncodeThreeAndWrite"):
                member = "WritePackedBase64Chars"; value = type.UInt64; store = true; break;
            case ("System.Buffers.Text.Base64Url/Base64UrlEncoderByte", "EncodeOneOptionallyPadTwo"):
                member = "WritePackedBase64Bytes"; value = type.UInt16; store = true; break;
            default: return;
        }

        bool Match(Instruction instruction)
        {
            if (!store && key.Item2 is "ToUpper" or "ToLower")
                return instruction.OpCode.Code == (value.MetadataType == MetadataType.Int16 ? Code.Ldind_I2 : Code.Ldind_U2);
            return instruction.OpCode.Code == Code.Call && instruction.Operand is GenericInstanceMethod call
                && call.DeclaringType.FullName == "System.Runtime.CompilerServices.Unsafe"
                && call.Name == (store ? "WriteUnaligned" : "ReadUnaligned")
                && call.GenericArguments.Count == 1 && call.GenericArguments[0].MetadataType == value.MetadataType;
        }

        // Fail on a changed upstream method instead of silently accepting a different packed layout.
        var accesses = source.Body.Instructions.Where(Match).ToArray();
        if (accesses.Length != 1) throw new InvalidOperationException($"Big-endian text contract: expected one packed access in {source.FullName}, found {accesses.Length}");
        var scope = assembly(new AssemblyNameReference("CsharpcCoreLib", new Version(1, 0, 0, 0)));
        var owner = new TypeReference("CsharpcCoreLib", "UpstreamEndianText", module, scope);
        var call = new MethodReference(member, store ? type.Void : value, owner);
        if (store) call.Parameters.Add(new ParameterDefinition(new PointerType(type.Void)));
        call.Parameters.Add(new ParameterDefinition(value));
        var access = map[accesses[0]];
        if (store) access.Operand = call;
        else destination.Body.GetILProcessor().InsertAfter(access, Instruction.Create(OpCodes.Call, call));
    }

    static void RewriteGuidParse(MethodDefinition source, MethodDefinition destination,
        Dictionary<Instruction, Instruction> map, ModuleDefinition module, Func<AssemblyNameReference, AssemblyNameReference> assembly)
    {
        // D/N parse into GuidResult's byte span in little-endian field order. The x64 pack
        // removed the big-endian normalization at the successful return.
        var sites = source.Body.Instructions.Where(i => i.OpCode.Code == Code.Ldsfld
            && i.Operand is FieldReference f && f.FullName == "System.Boolean System.BitConverter::IsLittleEndian"
            && i.Next?.OpCode.Code == Code.Brtrue_S && i.Next.Operand == i.Next.Next
            && i.Next.Next?.OpCode.Code == Code.Ldc_I4_1 && i.Next.Next.Next?.OpCode.Code == Code.Ret).ToArray();
        if (sites.Length != 1 || source.Body.Variables.Count == 0
            || source.Body.Variables[0].VariableType.FullName != "System.Span`1<System.Byte>")
            throw new InvalidOperationException($"Big-endian Guid parse contract changed: {source.FullName}");

        var scope = assembly(new AssemblyNameReference("CsharpcCoreLib", new Version(1, 0, 0, 0)));
        var owner = new TypeReference("CsharpcCoreLib", "UpstreamEndianText", module, scope);
        var call = new MethodReference("NormalizeParsedGuid", module.TypeSystem.Void, owner);
        call.Parameters.Add(new ParameterDefinition(destination.Body.Variables[0].VariableType));
        var load = map[sites[0]];
        load.OpCode = OpCodes.Ldloc_0;
        load.Operand = null;
        var branch = map[sites[0].Next];
        branch.OpCode = OpCodes.Call;
        branch.Operand = call;
    }
}
