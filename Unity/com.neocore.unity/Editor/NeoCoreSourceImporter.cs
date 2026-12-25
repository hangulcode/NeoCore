using System.IO;
using System.Text;
using UnityEditor.AssetImporters;
using UnityEngine;

namespace NeoCore.Unity.Editor
{
    [ScriptedImporter(2, "nc")]
    internal sealed class NeoCoreSourceImporter : ScriptedImporter
    {
        private static readonly UTF8Encoding Utf8 = new UTF8Encoding(false, true);

        public override void OnImportAsset(AssetImportContext context)
        {
            // ReadAllText는 BOM에 따라 UTF-16이나 UTF-32로 전환할 수 있다.
            // 원본 바이트를 먼저 검사하고 맨 앞의 UTF-8 BOM만 텍스트와 열 계산에서 제외한다.
            byte[] bytes = File.ReadAllBytes(context.assetPath);
            int start = bytes.Length >= 3 && bytes[0] == 0xEF && bytes[1] == 0xBB && bytes[2] == 0xBF ? 3 : 0;
            int invalid = FirstInvalidByte(bytes, start);
            if (invalid != bytes.Length)
            {
                context.LogImportError(EncodingError(context.assetPath, bytes, start, invalid));
                return;
            }

            var source = new TextAsset(Utf8.GetString(bytes, start, bytes.Length - start));
            source.name = Path.GetFileNameWithoutExtension(context.assetPath);
            context.AddObjectToAsset("source", source);
            context.SetMainObject(source);
        }

        // Mono와 .NET의 DecoderFallbackException.Index가 같은 입력에도 다를 수 있다.
        // NeoUtf8.h와 같이 잘못된 연속 바이트나 잘린 문자도 첫 바이트의 위치로 보고한다.
        // 올바른 UTF-8인 U+FFFD는 허용하되 소스에 쓸 수 없는 NUL은 주석 안에서도 거부한다.
        private static int FirstInvalidByte(byte[] bytes, int offset)
        {
            while (offset < bytes.Length)
            {
                byte first = bytes[offset];
                if (first == 0) break;
                if (first < 0x80) { ++offset; continue; }
                if (first < 0xC2 || first > 0xF4) break;

                int width = first < 0xE0 ? 2 : first < 0xF0 ? 3 : 4;
                if (bytes.Length - offset < width) break;
                for (int i = 1; i < width; ++i)
                    if ((bytes[offset + i] & 0xC0) != 0x80) return offset;

                // 과잉 인코딩, UTF-16 대리 코드, U+10FFFF 초과는 두 번째 바이트로 판별한다.
                byte second = bytes[offset + 1];
                if ((first == 0xE0 && second < 0xA0) || (first == 0xED && second >= 0xA0) ||
                    (first == 0xF0 && second < 0x90) || (first == 0xF4 && second >= 0x90)) break;
                offset += width;
            }
            return offset;
        }

        // 오류가 난 파일만 다시 훑는다. 콘솔의 ScriptEncodingError처럼 줄과 바이트 열은
        // 1부터 세며 CRLF는 한 줄바꿈으로, 단독 CR과 LF도 각각 한 줄바꿈으로 처리한다.
        private static string EncodingError(string path, byte[] bytes, int start, int invalid)
        {
            int line = 1, lineStart = start;
            for (int i = start; i < invalid; ++i)
            {
                if (bytes[i] != '\r' && bytes[i] != '\n') continue;
                if (bytes[i] == '\r' && i + 1 < invalid && bytes[i + 1] == '\n') ++i;
                ++line;
                lineStart = i + 1;
            }
            string message = bytes[invalid] == 0 ? "NUL character is not allowed in source"
                : "invalid UTF-8 in source. Save the file as UTF-8 with or without a BOM.";
            return path + ":" + line + ":" + (invalid - lineStart + 1) + ": " + message;
        }
    }
}
