// Offline audit: Cecil metadata only, never load or execute game assemblies.
using System;
using System.IO;
using System.Linq;
using System.Collections.Generic;
using System.Text.Json;
using Mono.Cecil;

static class SceneSerializationMetadata
{
    static readonly Dictionary<(string, string), string> Forwarders = new();
    static string AssemblyOf(TypeReference t)
    {
        var name = t.Scope is AssemblyNameReference ar ? ar.Name : t.Module.Assembly.Name.Name;
        for (int i = 0; i < 16; i++)
        {
            if (!Forwarders.TryGetValue((name, t.FullName), out var target)) return name;
            name = target;
        }
        throw new InvalidOperationException("Type forwarder cycle: " + t.FullName);
    }

    static object Ref(TypeReference t) => t switch
    {
        GenericParameter p => new { kind = "parameter", name = p.Name, position = p.Position },
        ArrayType a => new { kind = "array", rank = a.Rank, element = Ref(a.ElementType) },
        GenericInstanceType g => new { kind = "generic", element = Ref(g.ElementType), args = g.GenericArguments.Select(Ref).ToArray() },
        TypeSpecification s => new { kind = "unsupported", name = s.FullName },
        _ => new { kind = "named", name = t.FullName, asm = AssemblyOf(t) }
    };

    static IEnumerable<TypeDefinition> Types(IEnumerable<TypeDefinition> types)
    {
        foreach (var t in types) { yield return t; foreach (var n in Types(t.NestedTypes)) yield return n; }
    }

    static void Main(string[] args)
    {
        if (args.Length != 3) throw new ArgumentException("IL directory, publicized fields, output JSON required");
        var widened = new HashSet<string>(File.ReadLines(args[1]), StringComparer.Ordinal);
        var assemblies = Directory.GetFiles(args[0], "*.dll").OrderBy(p => p, StringComparer.Ordinal).ToArray();
        if (assemblies.Length > 100) throw new InvalidOperationException("Assembly budget exceeded");
        foreach (var path in assemblies)
        {
            using var asm = AssemblyDefinition.ReadAssembly(path);
            foreach (var t in asm.MainModule.ExportedTypes)
                if (t.IsForwarder && t.Scope is AssemblyNameReference target)
                    Forwarders.Add((asm.Name.Name, t.FullName), target.Name);
        }
        var result = new List<object>();
        foreach (var path in assemblies)
        {
            using var asm = AssemblyDefinition.ReadAssembly(path);
            foreach (var t in Types(asm.MainModule.Types))
            {
                if (result.Count >= 100000) throw new InvalidOperationException("Metadata type budget exceeded");
                result.Add(new { asm = asm.Name.Name, name = t.FullName, serializable = t.IsSerializable,
                    value = t.IsValueType, @enum = t.IsEnum, @abstract = t.IsAbstract, @interface = t.IsInterface,
                    generic = t.GenericParameters.Count, @base = t.BaseType == null ? null : Ref(t.BaseType),
                    fields = t.Fields.Where(f => !f.IsStatic && !f.IsInitOnly && !f.IsLiteral && !f.IsNotSerialized)
                        .Select(f => new { name = f.Name, type = Ref(f.FieldType), token = f.MetadataToken.ToInt32(),
                            visible = (f.IsPublic && !widened.Contains(t.FullName.Replace('/', '+') + "::" + f.Name)) || f.CustomAttributes.Any(a => a.AttributeType.FullName == "UnityEngine.SerializeField") }).ToArray() });
            }
        }
        using var output = new FileStream(args[2], FileMode.CreateNew);
        JsonSerializer.Serialize(output, result);
        Console.WriteLine($"{assemblies.Length} assemblies, {result.Count} metadata types (catalog only)");
    }
}
