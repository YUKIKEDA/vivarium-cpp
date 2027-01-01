# Python スクリプトを監視・ストリーミング実行する

`vivarium::Host` は、子プロセス起動時に `PYTHONUTF8=1`・`PYTHONIOENCODING=utf-8`・接続エンドポイント・認証トークン・`PYTHONPATH` を自動設定し、終了時にはプロセスツリーごと回収します。

## 1. run_script() で同期実行する

標準出力・標準エラー・終了コードをまとめて受け取る場合は `run_script()` を使います。

```cpp compile
#include <chrono>
#include <iostream>
#include <stop_token>

#include "vivarium/vivarium.hpp"

int execute_plugin(vivarium::Host& host, const std::string& script_path,
                   const std::string& sdk_dir, std::stop_token token) {
    vivarium::ScriptOptions options;
    options.script_path = script_path;
    options.sdk_directory = sdk_dir;
    options.timeout = std::chrono::seconds(30);
    options.max_captured_output_bytes = 256ULL * 1024ULL;

    vivarium::ScriptResult res = host.run_script(options, token);
    if (res.timed_out || res.cancelled) {
        std::cerr << "script stopped: timeout=" << res.timed_out
                  << " cancelled=" << res.cancelled << "\n";
        return 1;
    }
    std::cout << res.standard_output;
    return res.exit_code;
}
```

## 2. stream_script() で行出力を逐次受け取る

ログウィンドウやコンソールへリアルタイム表示したい場合は `stream_script()` を使います。

```cpp compile
#include <iostream>
#include <string>

#include "vivarium/vivarium.hpp"

vivarium::ScriptResult stream_plugin(vivarium::Host& host, const std::string& script_path,
                                     const std::string& sdk_dir) {
    vivarium::ScriptOptions options;
    options.script_path = script_path;
    options.sdk_directory = sdk_dir;

    return host.stream_script(options, [](const vivarium::ScriptOutputLine& line) {
        (line.is_stderr ? std::cerr : std::cout) << line.line << "\n";
    });
}
```

## 3. spawn_script() / kill_script() でバックグラウンド管理する

UI スレッドを止めずに常駐スクリプトを動かす場合は `spawn_script()` で監視 ID を受け取り、必要に応じて `kill_script()` で停止します。

```cpp compile
#include <cstdint>
#include <string>

#include "vivarium/vivarium.hpp"

void manage_background_script(vivarium::Host& host, const std::string& script_path,
                              const std::string& sdk_dir) {
    vivarium::ScriptOptions options;
    options.script_path = script_path;
    options.sdk_directory = sdk_dir;

    const std::uint64_t script_id = host.spawn_script(options);
    host.kill_script(script_id);
}
```

## 出力上限とプロセスツリー回収

- `max_captured_output_bytes`（既定 `1 MiB`）に達した時点で切り捨てフラグがラッチされます。後から短い行が流れても途中の欠落が隠れることはありません。
- Windows では `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE` 付き Job Object、POSIX ではプロセスグループ（`setpgid` / `kill(-pid, SIGKILL)`）を使い、子孫プロセスごと確実に終了します。
- 関連 API は [Host と Context リファレンス](../reference/cpp-host-and-context.md) を参照してください。
