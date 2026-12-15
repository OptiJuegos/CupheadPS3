using Csharpc.Frontend.Il;
using Csharpc.CodeGen;
using Microsoft.CodeAnalysis;

namespace Csharpc.Driver;

/// <summary>Explicit roots for names originating outside IL, for example serialized scene metadata.
/// The assembly must already be included as an IL reference. No runtime assembly loading is implied.</summary>
internal static class ReflectionRootManifest
{
    internal static IReadOnlyList<ExplicitReflectionRoot> Resolve(IEnumerable<string> files, IlAssemblySet il)
    {
        var result = new List<ExplicitReflectionRoot>();
        var seen = new Dictionary<ITypeSymbol, int>(SymbolEqualityComparer.Default);
        foreach (var file in files)
        {
            var lineNumber = 0;
            foreach (var line in File.ReadLines(file))
            {
                lineNumber++;
                if (string.IsNullOrWhiteSpace(line) || line.TrimStart().StartsWith('#')) continue;
                var fields = line.Split('\t');
                InvalidOperationException Error(string message) => new($"Reflection root '{file}:{lineNumber}': {message}");
                if (fields.Length is < 2 or > 3 || string.IsNullOrWhiteSpace(fields[0]) || string.IsNullOrWhiteSpace(fields[1]))
                    throw Error("expected assembly name<TAB>metadata type name[<TAB>metadata|allocation|serialized|members|all|list|array|xml|list-xml]");
                var kind = (fields.Length == 3 ? fields[2].Trim() : "all") switch
                {
                    "metadata" => ReflectionRootKind.Metadata,
                    "allocation" => ReflectionRootKind.Allocation,
                    "serialized" => ReflectionRootKind.Serialized,
                    "members" => ReflectionRootKind.Members,
                    "all" => ReflectionRootKind.All,
                    "list" => ReflectionRootKind.List,
                    "array" => ReflectionRootKind.Array,
                    "xml" => ReflectionRootKind.Xml,
                    "list-xml" => ReflectionRootKind.ListXml,
                    _ => throw Error("unknown reflection root kind"),
                };
                var assemblyName = fields[0].Trim();
                var typeName = fields[1].Trim();
                ITypeSymbol type;
                var collection = kind is ReflectionRootKind.List or ReflectionRootKind.ListXml or ReflectionRootKind.Array;
                // A collection row names its single element, not a CLR assembly-qualified
                // generic string. The reserved BCL scope accepts only the serialized scalar set.
                var compilation = il.Assemblies.FirstOrDefault()?.Compilation;
                if (assemblyName == "@bcl")
                {
                    if (!collection || compilation is null) throw Error("@bcl is only valid for collection elements with a bound IL reference");
                    var special = typeName switch
                    {
                        "System.Boolean" => SpecialType.System_Boolean, "System.Byte" => SpecialType.System_Byte,
                        "System.SByte" => SpecialType.System_SByte, "System.Char" => SpecialType.System_Char,
                        "System.Int16" => SpecialType.System_Int16, "System.UInt16" => SpecialType.System_UInt16,
                        "System.Int32" => SpecialType.System_Int32, "System.UInt32" => SpecialType.System_UInt32,
                        "System.Int64" => SpecialType.System_Int64, "System.UInt64" => SpecialType.System_UInt64,
                        "System.Single" => SpecialType.System_Single, "System.Double" => SpecialType.System_Double,
                        "System.String" => SpecialType.System_String, _ => SpecialType.None,
                    };
                    if (special == SpecialType.None) throw Error($"unsupported BCL serialization element '{typeName}'");
                    type = compilation.GetSpecialType(special);
                }
                else
                {
                    var candidates = il.Assemblies.Where(a => !a.IsCoreLib && !a.IsFramework &&
                        string.Equals(a.Name, assemblyName, StringComparison.OrdinalIgnoreCase)).ToArray();
                    if (candidates.Length != 1) throw Error($"expected exactly one app-local IL reference named '{assemblyName}', found {candidates.Length}");
                    var assembly = candidates[0];
                    var named = assembly.Symbol.GetTypeByMetadataName(typeName);
                    if (named is null || named.TypeKind == TypeKind.Error || !SymbolEqualityComparer.Default.Equals(named.ContainingAssembly, assembly.Symbol))
                        throw Error($"type '{typeName}' was not defined in '{assemblyName}'");
                    type = named;
                    compilation = assembly.Compilation;
                }
                if (collection || kind is ReflectionRootKind.Serialized or ReflectionRootKind.Xml)
                {
                    if (type is not INamedTypeSymbol { IsStatic: false, IsRefLikeType: false } element ||
                        TypeSubstitution.IsOpen(element) || element.TypeKind is not (TypeKind.Class or TypeKind.Struct or TypeKind.Enum or TypeKind.Interface))
                        throw Error($"unsupported closed serialization type '{typeName}'");
                    if (kind == ReflectionRootKind.Serialized && (element.IsAbstract || element.TypeKind is not (TypeKind.Class or TypeKind.Struct)))
                        throw Error($"serialized mode requires a concrete class or struct: '{typeName}'");
                    if (kind == ReflectionRootKind.Xml && (element.IsAbstract || element.TypeKind is not (TypeKind.Class or TypeKind.Struct or TypeKind.Enum)))
                        throw Error($"xml mode requires a concrete class, struct or enum: '{typeName}'");
                    if (kind == ReflectionRootKind.Array) type = compilation!.CreateArrayTypeSymbol(element);
                    else if (kind is ReflectionRootKind.List or ReflectionRootKind.ListXml)
                    {
                        var list = compilation!.GetTypeByMetadataName("System.Collections.Generic.List`1");
                        if (list is null || list.Arity != 1 || il.OwnerOf(list) is { IsFramework: false, IsCoreLib: false })
                            throw Error("cannot resolve the framework List<T> definition uniquely");
                        type = list.Construct(element);
                    }
                }
                if (seen.TryGetValue(type, out var index))
                {
                    if (kind > result[index].Kind) result[index] = new(type, kind);
                }
                else
                {
                    if (result.Count >= 4096) throw Error("explicit reflection root budget exceeded (4096 unique types)");
                    seen.Add(type, result.Count); result.Add(new(type, kind));
                }
            }
        }
        return result;
    }
}
