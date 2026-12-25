using System;
using System.Text;

namespace NeoCore.Unity
{
    // 컴파일 입력은 잘못된 UTF-16을 대체 문자로 바꾸면 원본과 다른 프로그램이 된다.
    // 실제 U+FFFD와 정상적인 서로게이트 쌍은 그대로 허용하고, 런타임 값의 변환은 바꾸지 않는다.
    internal static class CompileText
    {
        private static readonly UTF8Encoding Utf8 = new UTF8Encoding(false, true);

        // 인코딩에 실패했을 때만 원문을 다시 본다. DefineString은 따옴표와 이스케이프를
        // 추가하기 전의 문자열을 넘겨 호출자가 자신의 문자열에서 오류 위치를 찾을 수 있게 한다.
        private static int InvalidIndex(string text)
        {
            for (int i = 0; i < text.Length; ++i)
            {
                if (!char.IsSurrogate(text[i])) continue;
                if (!char.IsSurrogatePair(text, i)) return i;
                ++i;
            }
            throw new InvalidOperationException("Expected an unpaired UTF-16 surrogate");
        }

        internal static byte[] Argument(string text, string parameter, string original = null)
        {
            if (text == null) throw new ArgumentNullException(parameter);
            try { return Utf8.GetBytes(text); }
            catch (EncoderFallbackException error)
            {
                throw new ArgumentException("Unpaired surrogate at UTF-16 index " + InvalidIndex(original ?? text),
                    parameter, error);
            }
        }

        internal static byte[] Source(string source, string sourceName, out byte[] name)
        {
            if (source == null) throw new ArgumentNullException(nameof(source));
            name = Argument(sourceName, nameof(sourceName));
            try { return Utf8.GetBytes(source); }
            catch (EncoderFallbackException error)
            {
                // 네이티브 검사기처럼 먼저 나온 NUL을 우선하고, BOM은 열에서 제외한다.
                // CRLF는 한 줄로 세며 열은 줄 시작부터 유효한 부분을 UTF-8로 바꾼 바이트 수에 1을 더한다.
                int bad = InvalidIndex(source);
                int nul = source.IndexOf('\0', 0, bad);
                if (nul >= 0) bad = nul;
                int line = 1, start = source[0] == '\uFEFF' ? 1 : 0;
                for (int i = start; i < bad; ++i)
                {
                    if (source[i] != '\r' && source[i] != '\n') continue;
                    if (source[i] == '\r' && i + 1 < bad && source[i + 1] == '\n') ++i;
                    ++line;
                    start = i + 1;
                }
                int column = Utf8.GetByteCount(source, start, bad - start) + 1;
                string message = nul >= 0 ? "NUL character is not allowed in source" : "invalid UTF-16 in source (unpaired surrogate)";
                throw new InvalidOperationException(sourceName + ":" + line + ":" + column + ": " + message, error);
            }
        }
    }
}
