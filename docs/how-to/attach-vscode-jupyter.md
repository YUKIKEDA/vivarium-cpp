# VS Code / Jupyter から実行中ホストへアタッチする

ホストアプリを起動したまま、外部の VS Code や Jupyter Notebook から対話的に RPC を呼び出したい場合は、セッションディスカバリ機能を有効にします。

## 1. ホスト側でディスカバリ JSON を有効化する

```cpp compile
#include "vivarium/vivarium.hpp"

void enable_external_attach(vivarium::HostOptions& options) {
    options.window_title = "My Studio";
    options.enable_session_discovery = true;
}
```

`host.start()` を呼ぶと、現在ユーザー専用の `0700` ディレクトリ（Windows では `%LOCALAPPDATA%\Vivarium\sessions\<app_folder>`、POSIX では `$XDG_RUNTIME_DIR/vivarium/sessions/<app_folder>`、`XDG_RUNTIME_DIR` 未設定時は `/tmp/vivarium-<user>/sessions/<app_folder>`）へ `0600` 権限の JSON ファイルがアトミックに書き出されます。

`host.stop()` またはプロセス終了時に、このファイルは削除されます。PID 再利用を防ぐため、`processStartTime` も記録されます。

## 2. Python / Jupyter から一覧を取得して接続する

生成 SDK の `discover_sessions()` で稼働中のホストを検索できます。

```python
import studio

sessions = studio.discover_sessions()
for s in sessions:
    print(s["pid"], s["windowTitle"], s["endpoint"])

# 起動中のホストが 1 つなら引数なしで自動接続します。
with studio.connect() as app:
    print(app.note.list())

# 複数起動している場合は pid または window_title で絞り込みます。
with studio.connect(window_title="My Studio") as app:
    print(app.note.list())
```

環境変数 `<ENV_PREFIX>_PIPE` と `<ENV_PREFIX>_TOKEN` が設定されている場合は、ディスカバリファイルより環境変数が優先されます。

## 3. セキュリティ上の注意

- ディスカバリ JSON には 256-bit 認証トークンが含まれます。ファイル共有ディレクトリへ `session_discovery_base_dir` を向けないでください。
- 関連する解説は [セキュリティと隔離境界](../explanation/security-and-isolation.md) を参照してください。
