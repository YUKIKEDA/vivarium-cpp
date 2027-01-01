# チュートリアル: 最初の C++23 ホストと Python プラグインを作る

このチュートリアルでは、最小の C++23 ホストアプリと Python 3.11+ プラグインを作成し、型付き RPC・型付きドメインエラー・バッチトランザクション・進捗通知を動かします。

完了すると、実行ログに `caught domain error: 本文が空です。` と `NOTES=2` が表示されます。

## 前提環境

- C++23 対応コンパイラ（MSVC 14.38+、GCC 13+、Clang 16+）
- CMake 3.25 以上（Ninja 推奨）
- Python 3.11 以上

## 1. CMakeLists.txt を作成する

新しいディレクトリ `hello_vivarium/` を作り、`CMakeLists.txt` を配置します。

```cmake
cmake_minimum_required(VERSION 3.25)
project(hello_vivarium LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(Vivarium CONFIG REQUIRED)

add_executable(hello_vivarium main.cpp)
target_link_libraries(hello_vivarium PRIVATE vivarium::vivarium)
```

`VivariumConfig.cmake` は `cmake --install` で配置したプレフィックスを `-DCMAKE_PREFIX_PATH=...` で渡すと解決できます。

## 2. データ型と契約を定義する

`main.cpp` を作成します。`VIVARIUM_REGISTER_STRUCT` で構造体を登録し、`vivarium::Contract` にクエリとコマンドを登録します。

```cpp compile
#include <filesystem>
#include <iostream>
#include <mutex>
#include <string>
#include <vector>

#include "vivarium/vivarium.hpp"

namespace hello {

struct Note {
    int id = 0;
    std::string text;
};

struct EmptyNoteError {
    std::string reason;
};

}  // namespace hello

VIVARIUM_REGISTER_STRUCT(hello::Note, "Note", "保存されたノート。",
                         VIVARIUM_FIELD(hello::Note, id, "id", "連番 ID。"),
                         VIVARIUM_FIELD(hello::Note, text, "text", "本文。"));

VIVARIUM_REGISTER_STRUCT(hello::EmptyNoteError, "EmptyNoteError", "空テキストエラー。",
                         VIVARIUM_FIELD(hello::EmptyNoteError, reason, "reason", "エラー理由。"));

int main(int argc, char** argv) {
    vivarium::Contract contract("hello_studio");
    std::mutex mu;
    std::vector<hello::Note> notes;

    contract.command(
        "note.add",
        [&](const std::string& text) {
            if (text.empty()) {
                throw vivarium::DomainException<hello::EmptyNoteError>(
                    hello::EmptyNoteError{"本文が空です。"}, "Empty note");
            }
            std::lock_guard lock(mu);
            hello::Note n{static_cast<int>(notes.size()) + 1, text};
            notes.push_back(n);
            return n;
        },
        vivarium::Arg<std::string>("text", "追加する本文。"),
        vivarium::Doc("ノートを追加します。"),
        vivarium::Throws<hello::EmptyNoteError>{});

    contract.query(
        "note.list",
        [&]() {
            std::lock_guard lock(mu);
            return notes;
        },
        vivarium::Doc("ノート一覧を返します。"));

    const auto sdk_dir = std::filesystem::temp_directory_path() / "hello_vivarium_sdk";
    contract.export_python_sdk(sdk_dir.string());

    vivarium::HostOptions options;
    options.window_title = "Hello Vivarium";
    vivarium::Host host(contract, options);
    host.start();

    const auto plugin =
        (argc > 0 ? std::filesystem::absolute(argv[0]).parent_path() : std::filesystem::current_path()) /
        "plugin.py";
    vivarium::ScriptOptions script;
    script.script_path = plugin.string();
    script.sdk_directory = sdk_dir.string();
    script.on_output = [](const vivarium::ScriptOutputLine& line) {
        (line.is_stderr ? std::cerr : std::cout) << line.line << "\n";
    };
    const auto result = host.run_script(script);
    host.stop();
    std::filesystem::remove_all(sdk_dir);
    return result.exit_code;
}
```

このコードでは `contract.export_python_sdk(...)` が実行時に外部 PyPI 依存ゼロの `hello_studio` パッケージを生成します。

## 3. Python プラグインを書く

実行ファイルと同じディレクトリに `plugin.py` を作成します。

```python
import hello_studio

with hello_studio.connect() as app:
    try:
        app.note.add(text="")
        raise AssertionError("EmptyNoteErrorError が送出されるはずです")
    except hello_studio.EmptyNoteErrorError as exc:
        print(f"caught domain error: {exc.detail.reason}")

    with app.transaction("AddTwo"):
        app.note.add(text="first")
        app.note.add(text="second")

    notes = app.note.list()
    print(f"NOTES={len(notes)}")
```

`vivarium::Host::run_script` が `HELLO_STUDIO_PIPE`、`HELLO_STUDIO_TOKEN`、`PYTHONPATH` を子プロセスへ自動設定するため、プラグイン側は `hello_studio.connect()` を呼ぶだけで接続できます。

## 4. ビルドして実行する

```powershell
cmake -S hello_vivarium -B hello_vivarium/build -G Ninja -DCMAKE_PREFIX_PATH=<install_prefix>
cmake --build hello_vivarium/build
./hello_vivarium/build/hello_vivarium
```

標準出力に次が表示されれば成功です。

```text
caught domain error: 本文が空です。
NOTES=2
```

## 次のステップ

- UI イベントループへ統合する場合は [GUI イベントループ統合チュートリアル](gui-event-loop-studio.md) に進んでください。
- ゼロコピー共有メモリを使う手順は [共有メモリテンソルと DLPack を使う](../how-to/zero-copy-tensors-dlpack.md) を参照してください。
- 契約と型制限の背景は [コンパイル時スキーマと C++23 concepts](../explanation/compile-time-schema-and-concepts.md) で解説しています。
