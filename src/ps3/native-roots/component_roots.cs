// Offline IL scan: the objects the game creates at run time by type. AddComponent<T>, ScriptableObject.CreateInstance<T>,
// AddComponent(typeof(T)) and Resources.Load (generic, or cast to T right after) reach the engine's Lifecycle.NewManaged:
// a script (MonoBehaviour/ScriptableObject) needs its constructors by reflection, a built-in Unity class an allocation.
// Cecil metadata only; nothing executes. Output: reflection root manifest rows, sorted, one per concrete type.
using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using Mono.Cecil;
using Mono.Cecil.Cil;

static class ComponentRoots
{
    static readonly string[] Creators = ["UnityEngine.GameObject::AddComponent", "UnityEngine.ScriptableObject::CreateInstance", "UnityEngine.Resources::Load"];

    static bool IsCreator(MethodReference m) =>
        Creators.Contains(m.DeclaringType.FullName + "::" + m.Name);

    static bool DerivesFrom(TypeDefinition type, string name)
    {
        for (var t = type; t is not null; t = t.BaseType?.Resolve())
            if (t.FullName == name) return true;
        return false;
    }

    static int Main(string[] args)
    {
        if (args.Length != 2) { Console.Error.WriteLine("usage: component_roots <il directory> <output.tsv>"); return 2; }
        var resolver = new DefaultAssemblyResolver();
        resolver.AddSearchDirectory(args[0]);
        var found = new SortedSet<string>(StringComparer.Ordinal);
        foreach (var path in Directory.GetFiles(args[0], "*.dll").Order(StringComparer.Ordinal))
        {
            AssemblyDefinition assembly;
            try { assembly = AssemblyDefinition.ReadAssembly(path, new ReaderParameters { AssemblyResolver = resolver }); }
            catch (BadImageFormatException) { continue; }
            foreach (var type in assembly.MainModule.GetTypes())
                foreach (var method in type.Methods.Where(m => m.HasBody))
                {
                    var code = method.Body.Instructions;
                    for (int i = 0; i < code.Count; i++)
                    {
                        if (code[i].Operand is not MethodReference callee || !IsCreator(callee)) continue;
                        TypeReference created = callee is GenericInstanceMethod generic ? generic.GenericArguments[0]
                            // AddComponent(typeof(T)): ldtoken T; call GetTypeFromHandle; callvirt AddComponent(Type)
                            : i >= 2 && code[i - 2].OpCode == OpCodes.Ldtoken ? code[i - 2].Operand as TypeReference
                            // (T)Resources.Load(path), Resources.Load(path) as T
                            : i + 1 < code.Count && (code[i + 1].OpCode == OpCodes.Castclass || code[i + 1].OpCode == OpCodes.Isinst) ? code[i + 1].Operand as TypeReference
                            : null;
                        if (created is null or GenericParameter || created.ContainsGenericParameter) continue;
                        var definition = created.Resolve();
                        if (definition is null || definition.IsAbstract) continue;
                        if (!DerivesFrom(definition, "UnityEngine.Object")) continue;
                        var kind = DerivesFrom(definition, "UnityEngine.MonoBehaviour") || DerivesFrom(definition, "UnityEngine.ScriptableObject") ? "members" : "allocation";
                        found.Add(definition.Module.Assembly.Name.Name + "\t" + definition.FullName.Replace('/', '+') + "\t" + kind);
                    }
                }
        }
        File.WriteAllLines(args[1], found);
        Console.WriteLine($"{found.Count} component roots");
        return 0;
    }
}
