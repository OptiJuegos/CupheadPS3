// Array constructors are provided by the runtime, not by metadata MethodDefs.
#nullable disable
using System;
using System.Globalization;
using System.Reflection;

namespace CsharpcCoreLib
{
    internal static partial class ReflectionRuntime
    {
        private static object ActivatorCreateSzArray(Type type, BindingFlags flags, object[] args)
        {
            if (type.ContainsGenericParameters)
                throw new ArgumentException("Cannot create an instance of " + type + " because Type.ContainsGenericParameters is true.");
            // RuntimeType.CreateInstanceImpl supplies defaults only if no lookup flags were supplied.
            if (((int)flags & 0xff) == 0) flags |= BindingFlags.Instance | BindingFlags.Public | BindingFlags.CreateInstance;
            const BindingFlags required = BindingFlags.Instance | BindingFlags.Public;
            if ((flags & required) != required || args == null || args.Length != 1)
            {
                // A jagged array also has constructors taking multiple lengths. They are not the
                // single-length SZ-array constructor, and must not be mistaken for missing methods.
                if ((flags & required) == required && args != null && args.Length > 1 && type.GetElementType().IsArray)
                    throw new NotSupportedException("Activator.CreateInstance with multiple jagged array lengths is not supported by csharpc yet.");
                throw MissingArrayConstructor(type, false);
            }

            // The default binder widens only the primitive types that can widen to Int32.
            // A null argument is the default value of the value-type parameter.
            object value = args[0];
            int length;
            if (value == null) length = 0;
            else if (value is int n) length = n;
            else if ((flags & BindingFlags.ExactBinding) != 0) throw MissingArrayConstructor(type, false);
            else if (value is byte b) length = b;
            else if (value is sbyte sb) length = sb;
            else if (value is short s) length = s;
            else if (value is ushort us) length = us;
            else if (value is char c) length = c;
            else if (value is Enum && Type.GetTypeCode(value.GetType()) is TypeCode.Byte or TypeCode.SByte or TypeCode.Int16 or TypeCode.UInt16 or TypeCode.Int32)
                length = Convert.ToInt32(value, CultureInfo.InvariantCulture);
            else throw MissingArrayConstructor(type, true);

            // The allocation uses the exact array method table and real element size, not a
            // fabricated ConstructorInfo. Negative lengths overflow in array constructors.
            try
            {
                if (length < 0) throw new OverflowException();
                return ArrayExtras.CreateInstanceFromArrayType(type, length);
            }
            catch (Exception e) when ((flags & BindingFlags.DoNotWrapExceptions) == 0)
            {
                throw new TargetInvocationException(e);
            }
        }

        private static MissingMethodException MissingArrayConstructor(Type type, bool binderFailed)
        {
            string message = "Constructor on type '" + type.FullName + "' not found.";
            return binderFailed ? new MissingMethodException(message, new MissingMethodException("Member not found."))
                : new MissingMethodException(message);
        }
    }
}
