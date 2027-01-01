# C++ API リファレンス: Host と Context

対象ヘッダ: `vivarium/host.hpp`、`vivarium/host_options.hpp`、`vivarium/context.hpp`

運用手順は [UI スレッドへ RPC を直列化する](../how-to/ui-thread-marshaling.md) および [Python スクリプトを監視・ストリーミング実行する](../how-to/supervise-and-stream-scripts.md) を参照してください。

## Host

```{doxygenclass} vivarium::Host
:members:
```

## HostOptions

```{doxygenstruct} vivarium::HostOptions
:members:
```

### 既定値一覧

| フィールド | 既定値 | 説明 |
| --- | --- | --- |
| `max_frame_bytes` | `64 MiB` | LSP `Content-Length` 最大バイト数 |
| `max_buffered_notifications_per_session` | `4096` | 通知キュー上限（超過時は非ブロッキング破棄） |
| `max_pending_responses_per_session` | `8192` | 待機応答上限（超過時は切断） |
| `max_batch_commands` | `4096` | 1 バッチトランザクションの最大コマンド数 |
| `handshake_timeout` | `15000 ms` | 未認証接続のタイムアウト |
| `allow_interactive_transactions` | `false` | 実験的対話型 Tx の許可フラグ（Opt-in） |
| `interactive_transaction_timeout` | `30000 ms` | 対話型 Tx のアイドル自動ロールバック時間 |
| `max_leases_per_session` | `1024` | 1 セッションあたり共有メモリリース上限 |
| `include_exception_details` | `true` | `-32603` 応答へ例外生メッセージを含めるか |

## スクリプト監視型

### ScriptOutputLine

```{doxygenstruct} vivarium::ScriptOutputLine
:members:
```

### ScriptResult

```{doxygenstruct} vivarium::ScriptResult
:members:
```

### ScriptOptions

```{doxygenstruct} vivarium::ScriptOptions
:members:
```

## コンテキスト・進捗・トランザクション・UI キュー

### RequestContext

```{doxygenclass} vivarium::RequestContext
:members:
```

### Progress

```{doxygenstruct} vivarium::Progress
:members:
```

### ProgressReporter

```{doxygenclass} vivarium::ProgressReporter
:members:
```

### TransactionLeaseTracker

```{doxygenclass} vivarium::TransactionLeaseTracker
:members:
```

### TransactionHandler

```{doxygenclass} vivarium::TransactionHandler
:members:
```

### UiTaskQueue

```{doxygenclass} vivarium::UiTaskQueue
:members:
```
