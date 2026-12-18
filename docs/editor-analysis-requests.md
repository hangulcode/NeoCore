# NeoCore 편집기 분석 기능 요청

[Implementation, verification and measurements](EditorAnalysis.md)

기준 커밋은 `2c9d56c`이다. 아래 네 항목을 모두 요청한다. 번호는 권장 구현 순서다.
내장 편집기와 VS Code가 같은 소스에서 같은 후보와 함수 서명을 표시하도록
[편집기 분석 API](../NeoSource/NeoCoreCompiler.h)를 확장한다.
새 내장 함수나 호스트 메서드를 등록할 때 편집기마다 목록을 따로 고칠 필요가 없어야 한다.

예시의 `|`는 커서다. 표시가 없으면 코드 끝에 커서를 둔다.
분석기에 넘길 때는 이 표시를 빼고 해당 위치의 UTF-8 바이트 오프셋을 전달한다.

## 1. 점 앞 표현식의 실제 타입 반환

현재 `EditorVariableLookup::Describe`는 `receivers`에 메서드 소유자와 제외할 API 플래그를 기록한다.
예를 들어 `m.keys().`에서 소유자가 `list`라는 사실은 알 수 있지만, 원소 타입을 표시할 `type`은 비어 있다.

**요청** — `AnalyzeStaticEditor`가 수신자의 타입을 판정했다면 `StaticEditorContext::receivers`의
`type`에도 제네릭 인자와 저장 형식을 포함한 타입을 채운다. 추천과 인자 안내에서 같은 결과를 사용한다.
[내장 API 선언](../NeoSource/NeoCoreApiTable.inc)의 `Self`, `T`, `K`, `V`를 실제 타입으로 치환할 수 있어야 한다.

| 편집 중인 코드 | 점 앞의 타입 | 확인할 결과 |
|---|---|---|
| `map<string, int> m; m.keys().` | `list<string>` | `append`의 첫 인자가 `string value` |
| `list<list<int>> groups; groups[0].` | `list<int>` | `pop()`의 반환 타입이 `int` |
| `array32<int> a; a.clone().` | `array32<int>` | `copy_from`의 원본 배열도 `array32<int>` |
| `map<string, int> m; m.try_get("id", ` | `map<string, int>` | 두 번째 인자 `out int value` 강조 |

**완료 기준** — 직접 선언, 색인, 구조체 필드, 연쇄 호출에 같은 규칙을 적용한다.
기존 `methodOwner`와 `excludedApiFlags`를 유지하고, 지원하지 않는 원소 타입의 메서드를 추천하지 않는다.

## 2. 호스트 프로퍼티와 메서드의 반환 타입 추적

현재 `predefinedTypes`로 전달하는 이름만으로는 호스트 객체의 멤버 관계를 알 수 없다.
[HostSchema](HostBindings.md)를 읽기 전용으로 받아 전역 객체부터 프로퍼티와 메서드 반환 타입을 차례로 따라가도록 한다.
실제 객체 생성, getter 호출, 메서드 실행이나 `HostBindings` 연결은 필요 없어야 한다.

시험용 스키마에 전역 객체 `Services`, 프로퍼티 `Services.Scene`, 메서드 `Scene.Find(string name) -> GameObject`,
프로퍼티 `GameObject.Name -> string`을 등록한다.

- `Services.Scene.|`에서 `Find`가 보이고 `Services.Scene.Find(|`에서 인자와 반환 타입이 보인다.
- `Services.Scene.Find("Tree").|`에서 `GameObject`의 멤버가 보인다.
- `Services.Scene.Find("Tree").Name.|`에서 문자열 메서드가 보인다.

**완료 기준** — 시험용 스키마에 새 멤버를 추가하면 편집기 코드 수정 없이 후보에 반영된다.
지역 변수가 전역 객체 이름을 가리면 해당 변수의 타입을 따른다. 스키마가 없는 기존 호출도 동작한다.

## 3. 가져온 모듈의 공개 심볼과 함수 서명 조회

`2c9d56c`에서는 [ModuleEnumHints](../NeoSource/NeoCoreModules.h)의 `members`와 `functionResults`를 통해
열거형과 직접 가져온 공개 함수의 반환 타입을 전달한다. 이 정보를 확장해 모듈 별칭 뒤의 후보와 호출 인자까지 제공한다.

시험용 `labels.nc`에 다음 선언을 둔다.

```nc
public enum Ink { Black, White };
public struct Label { string text; };
public list<int> IDs(int limit = 10) { return [limit]; }
int Private() { return 0; }
```

- `import labels as p;` 뒤에 `p.|`를 입력하면 `Ink`, `Label`, `IDs`가 보이고 `Private`은 제외된다.
- `p.IDs(|`에서 `int limit = 10`과 반환 타입 `list<int>`를 안내한다. `p.IDs().|`에도 1번 규칙을 적용한다.
- `p.Ink.|`에서는 `Black`, `White`가 보인다. `p.Label` 타입 변수에서는 `text`가 보인다.

**완료 기준** — 컴파일러의 공개 범위와 별칭 규칙을 따른다. 함수의 인자 이름, 타입, `out`, 기본값을 보존한다.
열린 파일의 미저장 내용이 디스크보다 우선한다. 별칭을 바꾸거나 가져오기를 지우면 이전 후보가 사라진다.

## 4. 문서별 증분 분석과 결과 재사용

현재 [AnalyzeStaticEditor 구현](../NeoSource/NeoCoreCompiler.cpp)은 요청마다 소스를 다시 토큰화하고 파싱한다.
문서별 분석 상태를 유지하고, 편집기가 문서 버전과 변경 구간을 전달할 수 있게 한다.

| 변경 내용 | 기대 동작 |
|---|---|
| 같은 버전에서 커서만 이동하거나 추천과 인자 안내를 연달아 요청 | 토큰과 구문 트리를 재사용하고 현재 위치의 범위만 조회 |
| `math.` → `math.s` → `math.si` | 수신자가 같으면 기존 후보를 필터링하고 파일 전체 재분석을 생략 |
| 변수 선언, 모듈 공개 서명, 호스트 스키마 변경 | 영향을 받는 분석 결과를 무효화하고 새 타입과 후보를 반영 |
| 문서 닫기 또는 프로젝트 전환 | 해당 문서의 분석 상태를 해제하고 다른 프로젝트와 분리 |

**완료 기준** — 같은 편집 순서를 전체 재분석 방식과 비교해 후보, 타입, 서명, 현재 인자 번호가 일치해야 한다.
긴 문서에서 전체 파싱 횟수, 재사용 횟수, 응답 시간과 메모리를 기록한다. 변경 범위를 확정할 수 없으면 전체 분석으로 복구한다.
늦게 끝난 이전 버전의 결과가 최신 추천을 덮어쓰지 않아야 한다.

## 공통 검증

NeoCore 분석 API를 직접 호출하는 회귀 시험과 [언어 서버 회귀 시험](../Tests/lsp_editor_regression.py)에 위 사례를 추가한다.
닫히지 않은 괄호와 입력 중인 식에서도 확인 가능한 타입만 사용한다. 주석과 문자열 안에서는 멤버 후보를 띄우지 않는다.
기존 컴파일 결과와 실행 의미는 유지한다.
