using System.Runtime.InteropServices;
using Csharpc.Llvm;
using Microsoft.CodeAnalysis;

namespace Csharpc.CodeGen;

/// <summary>
/// Reference maps for the compacting collector (docs/adr/0027-selective-compaction.md): where the heap
/// references of an instance, or of an array element, are. A method table names its map in the top bits
/// of its flags; types laid out alike share one. A type without a map is scanned conservatively and what
/// it names stays where it is, so whenever a layout is not certain it gets none.
/// </summary>
public sealed partial class ModuleCodeGen
{
    /// <summary>CSRT_MT_REF_MAP_SHIFT in src/runtime/csrt.h: the map's 1-based number in the flags' top 12 bits.</summary>
    private const int ReferenceMapShift = 20;
    private const int MaxReferenceMaps = 4095;

    private readonly List<ushort[]> _referenceMaps = [];
    private readonly Dictionary<string, int> _referenceMapNumbers = new(StringComparer.Ordinal);

    /// <summary>The map bits of a class method table's flags, or 0.</summary>
    private int ClassReferenceMapFlags(ClassLayout layout)
    {
        if (!Types.Target.IsPs3 || layout.InstanceType.Handle == 0) return 0;
        var references = 0;
        foreach (var slot in layout.SlotOrder)  // inherited slots first
        {
            var found = slot is IFieldSymbol field ? CountReferences(field.Type, 0) : 1; // an event's delegate slot
            if (found < 0) return 0;
            references += found;
        }
        return ReferenceMapFlags(layout.InstanceType, references, skip: 1);  // the method table at offset 0
    }

    /// <summary>The map bits of a flags word for an array of structs holding references, or 0.</summary>
    private int ElementReferenceMapFlags(ITypeSymbol element)
    {
        if (!Types.Target.IsPs3 || element.IsReferenceType || IsCanonDependent(element)) return 0;
        var references = CountReferences(element, 0);
        return references <= 0 ? 0 : ReferenceMapFlags(Types.Storage(element), references, skip: 0);
    }

    // The number of reference fields a value of the type holds, or -1 when the layout can't be trusted
    // to keep each one in a pointer of its own (unions, explicit layouts, unbound type parameters).
    private int CountReferences(ITypeSymbol type, int depth)
    {
        if (type is ITypeParameterSymbol || depth > 8) return -1;
        if (type.IsReferenceType) return 1;
        if (!Optimizations.IsReferenceOrContainsReferences(type)) return 0;
        if (CoreLib.Map(type) is not INamedTypeSymbol { TypeKind: TypeKind.Struct } value) return -1;
        if (value.GetAttributes().Any(a => a.AttributeClass is { Name: "StructLayoutAttribute" }
                && a.ConstructorArguments is [{ Value: int kind }] && kind == (int)LayoutKind.Explicit)) return -1;
        var total = 0;
        foreach (var field in value.GetMembers().OfType<IFieldSymbol>())
        {
            if (field.IsStatic || field.IsConst || field.IsFixedSizeBuffer) continue;
            var found = CountReferences(field.Type, depth + 1);
            if (found < 0) return -1;
            total += found;
        }
        return total;
    }

    private int ReferenceMapFlags(LLVMTypeRef type, int references, ulong skip)
    {
        var offsets = new List<ushort>();
        if (!AddPointerOffsets(type, 0, offsets)) return 0;
        offsets.RemoveAll(offset => offset < skip);
        // Fewer pointers than reference fields: one is kept some other way, so the map would miss it.
        // No pointers at all still gets no map and is scanned: the runtime keeps pointers past some types' fields.
        if (offsets.Count == 0 || offsets.Count < references) return 0;
        var key = string.Join(',', offsets);
        if (!_referenceMapNumbers.TryGetValue(key, out var number))
        {
            if (_referenceMaps.Count == MaxReferenceMaps) return 0;
            _referenceMaps.Add([.. offsets]);
            _referenceMapNumbers[key] = number = _referenceMaps.Count;
        }
        return number << ReferenceMapShift;
    }

    private bool AddPointerOffsets(LLVMTypeRef type, ulong at, List<ushort> offsets)
    {
        switch (type.Kind)
        {
            case LLVMTypeKind.Pointer:
                if (at > ushort.MaxValue) return false;
                offsets.Add((ushort)at);
                return true;
            case LLVMTypeKind.Struct:
                for (uint i = 0, n = Native.LLVMCountStructElementTypes(type); i < n; i++)
                    if (!AddPointerOffsets(Native.LLVMStructGetTypeAtIndex(type, i),
                            at + Native.LLVMOffsetOfElement(Types.Target.DataLayout, type, i), offsets)) return false;
                return true;
            case LLVMTypeKind.Array:
                var element = Native.LLVMGetElementType(type);
                if (element.Kind is not (LLVMTypeKind.Pointer or LLVMTypeKind.Struct or LLVMTypeKind.Array)) return true;
                var size = Types.Target.SizeOf(element);
                for (ulong i = 0, n = Native.LLVMGetArrayLength2(type); i < n; i++)
                    if (!AddPointerOffsets(element, at + i * size, offsets)) return false;
                return true;
            default:
                return true;
        }
    }

    /// <summary>The table csrt looks maps up in: each entry is a count followed by that many byte offsets.</summary>
    private void EmitReferenceMaps()
    {
        if (!Types.Target.IsPs3) return;
        var maps = _referenceMaps.Select((offsets, index) =>
        {
            var values = offsets.Prepend((ushort)offsets.Length).Select(v => Llvm.ConstInt(Llvm.I16, v)).ToArray();
            var init = LlvmContext.ConstArray(Llvm.I16, values);
            return Module.AddGlobal($"csrt.refmap.{index + 1}", Native.LLVMTypeOf(init), init,
                constant: true, linkage: LLVMLinkage.Private);
        }).ToArray();
        var table = LlvmContext.ConstArray(Llvm.Ptr, maps);
        Module.AddGlobal("csrt_gc_ref_maps", Native.LLVMTypeOf(table), table, constant: true, linkage: LLVMLinkage.External);
    }
}
