# ポータブル CPython を解決・自動同梱する

利用者のマシンに Python 3.11+ がインストールされていない環境向けに、`vivarium-cpp` は検証済みの CPython ポータブル配布を取得・展開する API を内蔵しています。

内蔵マニフェストには CPython `3.14.11` と `3.15.3` の計 16 エントリ（Windows embeddable・Windows/Linux/macOS の `python-build-standalone`）が SHA-256 付きでピン留めされています。

## 1. 既存の Python 3.11+ を解決する

`resolve_python()` は「明示パス → 同梱ディレクトリ（`<app_base_dir>/python`） → `PATH`」の順で探索し、バージョン検証結果をプロセス内キャッシュに保存します。

```cpp compile
#include <iostream>

#include "vivarium/vivarium.hpp"

void print_python_info() {
    auto res = vivarium::resolve_python();
    if (!res.has_value()) {
        std::cerr << res.error().message << "\n";
        return;
    }
    std::cout << res->executable_path << " (" << res->version << ", " << res->source << ")\n";
}
```

## 2. ポータブル CPython を展開する

オフラインインストーラーや CI キャッシュでは `archive_path` を指定し、オンライン初期化では空のままにします。

```cpp compile
#include <iostream>
#include <string>

#include "vivarium/vivarium.hpp"

void provision_portable_python(const std::string& out_dir, const std::string& local_archive) {
    vivarium::PythonBundleOptions options;
    options.output_directory = out_dir;
    options.version = "3.14.11";
    options.archive_path = local_archive;
    options.patch_windows_pth = true;
    options.on_progress = [](const std::string& msg) { std::cout << msg << "\n"; };

    auto exe = vivarium::ensure_python_bundle(options);
    if (!exe.has_value()) {
        std::cerr << exe.error().message << "\n";
        return;
    }
    std::cout << "provisioned: " << *exe << "\n";
}
```

## 3. Windows embeddable での PYTHONPATH 橋渡し

Windows embeddable 配布は `python3xx._pth` の仕様により既定で `PYTHONPATH` を無視します。`patch_windows_pth = true`（既定）にすると、以下を自動適用します。

1. `._pth` 内の `import site` を有効化します。
2. 展開先に `sitecustomize.py` を配置し、`os.environ["PYTHONPATH"]` を `sys.path` へ追加します。

## 4. セキュリティ検査

- オンライン取得は `https://` と `curl --proto =https --tlsv1.2` に制限し、最大 `512 MiB`（`max_download_bytes`）までとします。
- 展開前に全メンバー名を検査して絶対パス・ドライブレター・`..` を拒否します。
- 展開後はシンボリックリンク脱出および合計展開サイズ上限（`max_extracted_bytes`、既定 `2 GiB`）を検査します。
- 関連 API は [Errors と Python リファレンス](../reference/cpp-errors-and-python.md) を参照してください。
