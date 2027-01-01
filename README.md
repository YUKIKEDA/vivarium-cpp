# vivarium-cpp

`vivarium-cpp` は、C++23 デスクトップアプリ（Qt / Win32 / Dear ImGui / GLFW）へ **アウトオブプロセスの Python 3.11+ プラグイン基盤** を組み込むためのライブラリです。

- **リポジトリ内 C++ 依存は最小**: `nlohmann_json`（v3.11.3）のみ（テスト時のみ GoogleTest）。OpenSSL や libarchive は使いません。
- **単一情報源の契約**: C++23 の `vivarium::Contract` と `VIVARIUM_REGISTER_*` マクロから JSON-RPC 2.0 スキーマと **外部 PyPI 依存ゼロの Python 3.11+ SDK**（同期 `Client` / `asyncio` `AsyncClient`、`@dataclass(slots=True)`、`StrEnum`、判別共用体、型付きドメイン例外）を生成します。
- **ゼロコピー共有メモリ**: `1 リース = 1 OS マッピング` と 3 フェーズ原子的確保により、`SharedBlob` / `SharedTensor<T>` を Python の `memoryview`・NumPy・DLPack（PyTorch / JAX / CuPy）へコピーなしで渡します。
- **安全な既定値**: バッチトランザクションは常に有効です。対話型トランザクションは **実験的（Experimental / Opt-in）** であり、既定値は `allow_interactive_transactions = false`（有効化時のアイドル期限は既定 30 秒）です。
- **ポータブル CPython 自動同梱**: CPython `3.14.11` / `3.15.3` の 16 エントリを内蔵マニフェストにピン留めし、HTTPS・SHA-256・パストラバーサル検査・Windows `._pth` ブリッジ付きで展開します。

## アーキテクチャ

```mermaid
flowchart LR
    subgraph Host["C++23 ホストプロセス"]
        C["vivarium::Contract<br/>(Serializable&lt;T&gt; + IR)"]
        H["vivarium::Host<br/>(ExecutionGate / Tx / SHM)"]
        UI["UiTaskQueue<br/>(Qt / Win32 / ImGui)"]
        C --> H
        H <--> UI
    end

    subgraph Guest["Python 3.11+ ゲストプロセス"]
        SDK["生成 SDK<br/>(Client / AsyncClient)"]
        DL["DLPack / memoryview<br/>(__array_interface__)"]
        SDK <--> DL
    end

    H <-->|"Named Pipe / AF_UNIX<br/>LSP Content-Length JSON-RPC 2.0<br/>256-bit 定数時間認証"| SDK
    H <-.->|"ゼロコピー共有メモリ<br/>(1 リース = 1 マッピング)"| DL
```

## クイックスタート

### 1. CMake で取り込む

`find_package(Vivarium CONFIG REQUIRED)` または `FetchContent` で利用できます。

```cmake
include(FetchContent)
FetchContent_Declare(
    vivarium_cpp
    GIT_REPOSITORY https://github.com/YUKIKEDA/vivarium-cpp.git
    GIT_TAG        main
)
FetchContent_MakeAvailable(vivarium_cpp)

add_executable(my_studio main.cpp)
target_link_libraries(my_studio PRIVATE vivarium::vivarium)
```

### 2. C++23 ホストを書く

```cpp compile
#include <iostream>
#include <string>

#include "vivarium/vivarium.hpp"

namespace demo {

struct Note {
    int id = 0;
    std::string text;
};

}  // namespace demo

VIVARIUM_REGISTER_STRUCT(demo::Note, "Note", "ノート項目。",
                         VIVARIUM_FIELD(demo::Note, id, "id", "ノート ID。"),
                         VIVARIUM_FIELD(demo::Note, text, "text", "ノート本文。"));

int main() {
    vivarium::Contract contract("demo");
    int next_id = 0;

    contract.command(
        "note.add",
        [&](const std::string& text) {
            return demo::Note{++next_id, text};
        },
        vivarium::Arg<std::string>("text", "追加する本文。"),
        vivarium::Doc("ノートを追加します。"));

    contract.export_python_sdk("./generated_sdk");

    vivarium::HostOptions options;
    options.window_title = "Demo Studio";
    vivarium::Host host(contract, options);
    host.start();
    std::cout << host.endpoint() << "\n";
    host.stop();
    return 0;
}
```

### 3. Python ゲストから呼ぶ

```python
import demo

with demo.connect() as app:
    note = app.note.add(text="Hello from Python")
    with app.transaction("BatchAdd"):
        app.note.add(text="Second note")
    print(note.id, note.text)
```

## ビルド・テスト・品質ゲート

```powershell
# 構成と警告エラー化ビルド
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DVIVARIUM_WARNINGS_AS_ERRORS=ON
cmake --build build

# GoogleTest + Python ランタイム unittest
ctest --test-dir build --output-on-failure

# サンプル実行
./build/vivarium_console_studio
./build/vivarium_gui_pump_studio

# Doxygen + API 網羅性 + cpp compile + Sphinx 検証
uv run --with sphinx --with breathe --with furo --with myst-parser python tools/check_quality.py --build-dir build --check-format
```

## ドキュメント構成（Diátaxis）

ドキュメントは `docs/` 配下に Doxygen XML + Breathe + MyST Markdown + Furo で構成されています。

- **Tutorials**: 初めてのホスト＋プラグイン構築、UI イベントループ統合
- **How-to Guides**: UI スレッド直列化、トランザクション、ゼロコピーテンソル、スクリプト監視、CPython 同梱、VS Code / Jupyter アタッチ
- **Reference**: 全公開 C++23 API、生成 Python SDK、ワイヤプロトコルと型対応表
- **Explanation**: アウトオブプロセス設計、`Serializable<T>` 概念、並行制御と共有メモリ、セキュリティ境界

詳細は [docs/index.md](docs/index.md) を参照してください。

## ライセンス

MIT License（[LICENSE](LICENSE)）
