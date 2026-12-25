using System;
using System.IO;
using System.Text;
using NeoCore.Unity.Editor;
using UnityEditor.AssetImporters;
using UnityEngine;

// 에디터 없이 실제 OnImportAsset을 호출한다. 기록한 오류와 등록한 에셋만 관찰한다.
// check_managed.ps1은 이 파일을 별도로 빌드하고 설치된 Unity API로도 임포터를 컴파일한다.
namespace UnityEngine
{
    public sealed class TextAsset
    {
        public string name;
        public readonly string text;
        public TextAsset(string text) { this.text = text; }
    }
}

namespace UnityEditor.AssetImporters
{
    public sealed class ScriptedImporterAttribute : Attribute
    {
        public ScriptedImporterAttribute(int version, string extension) {}
    }

    public abstract class ScriptedImporter
    {
        public abstract void OnImportAsset(AssetImportContext context);
    }

    public sealed class AssetImportContext
    {
        public string assetPath;
        public string Error;
        public TextAsset Added, Main;
        public void LogImportError(string message) { Error += message; }
        public void AddObjectToAsset(string id, TextAsset asset) { Added = asset; }
        public void SetMainObject(TextAsset asset) { Main = asset; }
    }
}

internal static class SourceImporterSmoke
{
    private const string Invalid = "invalid UTF-8 in source. Save the file as UTF-8 with or without a BOM.";
    private const string Nul = "NUL character is not allowed in source";
    private static readonly string FileName = Path.Combine(Path.GetTempPath(), "neocore-" + Guid.NewGuid().ToString("N") + ".nc");

    private static AssetImportContext Import(byte[] bytes)
    {
        File.WriteAllBytes(FileName, bytes);
        var context = new AssetImportContext { assetPath = FileName };
        new NeoCoreSourceImporter().OnImportAsset(context);
        return context;
    }

    private static void Accept(string source, bool bom)
    {
        var result = Import(Encoding.UTF8.GetBytes((bom ? "\uFEFF" : "") + source));
        if (result.Error != null || result.Main == null || result.Main != result.Added ||
            result.Main.name != Path.GetFileNameWithoutExtension(FileName) || result.Main.text != source)
            throw new InvalidOperationException("Valid UTF-8 was changed or rejected: " + result.Error);
    }

    private static void Reject(string prefix, int line, int column, string message, params byte[] tail)
    {
        byte[] bytes = Encoding.UTF8.GetBytes(prefix);
        int offset = bytes.Length;
        Array.Resize(ref bytes, offset + tail.Length);
        tail.CopyTo(bytes, offset);
        var result = Import(bytes);
        string expected = FileName + ":" + line + ":" + column + ": " + message;
        if (result.Error != expected || result.Main != null || result.Added != null)
            throw new InvalidOperationException("Expected " + expected + ", got " + (result.Error ?? "no error"));
    }

    public static void Main()
    {
        try
        {
            foreach (bool bom in new[] { false, true })
            {
                Accept("", bom);
                Accept("string name = \"한글 이름 😀 \uFFFD\";\r\n// \u0080\u07FF\u0800\uD7FF\uE000\U00010000\U0010FFFF", bom);
                string prefix = (bom ? "\uFEFF" : "") + "string name = \"";
                Reject(prefix, 1, 16, Invalid, 0xC7, 0xD1, 0xB1, 0xDB, 0x20, 0xC0, 0xCC, 0xB8, 0xA7, 0x22, 0x3B);
                Reject(prefix, 1, 16, Invalid, 0xFF, 0);
                Reject(prefix, 1, 16, Nul, 0, 0xFF);
            }
            Reject("", 1, 1, Invalid, 0xFF, 0xFE, 0x41, 0);
            Reject("", 1, 1, Invalid, 0xFE, 0xFF, 0, 0x41);
            Reject("", 1, 1, Invalid, 0xFF, 0xFE, 0, 0);
            Reject("", 1, 1, Nul, 0, 0, 0xFE, 0xFF);
            Reject("// ", 1, 4, Invalid, 0x80);
            Reject("// ", 1, 4, Invalid, 0xC0, 0x80);
            Reject("// ", 1, 4, Invalid, 0xE0, 0x80, 0x80);
            Reject("// ", 1, 4, Invalid, 0xED, 0xA0, 0x80);
            Reject("// ", 1, 4, Invalid, 0xF0, 0x8F, 0xBF, 0xBF);
            Reject("// ", 1, 4, Invalid, 0xF4, 0x90, 0x80, 0x80);
            Reject("// ", 1, 4, Invalid, 0xE2, 0x82, 0x41);
            Reject("\uFEFF// file\r\n// 한글", 2, 10, Invalid, 0xE2, 0x82);
            Reject("// a\r// b\n// 😀", 3, 8, Nul, 0);
            Console.WriteLine("NeoCore source importer passed UTF-8, BOM, NUL and byte location checks.");
        }
        finally { File.Delete(FileName); }
    }
}
