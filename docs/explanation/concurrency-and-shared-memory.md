# 並行制御・順序保証・共有メモリ

## ExecutionGate と単一 FIFO 送信チャネル

パイプライン化された RPC で順序逆転や飢餓を防ぐため、`vivarium-cpp` は 2 つの不変条件を構造で強制します。

1. **受信スレッド上での同期チケット発行**
   `Host::Impl::process_frame()` がワーカースレッドを起動する前に `ExecutionGate::enqueue()` を同期呼び出しします。スレッドプールや OS の起床順に依存せず、到着順の FIFO が保たれます。
2. **応答と通知の単一送信キュー**
   RPC 応答・`$/progress`・`rpc.event` はセッションごとに 1 本の `outbound` キューへ入り、1 本の `writer_thread` から順次書き出されます。これにより `$/progress(1.0)` が完了応答に追い越される現象が起きません。滞留耐性として、通知のみ `max_buffered_notifications_per_session` 超過時に非ブロッキング破棄し、応答待機数が上限を超えた場合はセッションを切断します。

## 1 リース = 1 OS マッピングと 3 フェーズ原子的確保

`SharedMemoryManager` は、並列確保とゲスト切断が同時発生しても Use-After-Free（解放済みマッピングへの参照復活）を起こさないよう、次の 3 フェーズでリースを作成します。

1. ロック内でクォータを予約し、切断済みセッションを拒否します。
2. ロック外で OS マッピング（Windows Named Mapping または POSIX `0600` ファイル `mmap`）を作成します。
3. 再度ロックしてセッション生存と破棄状態を再検証し、最初から `ref_count = add_host_pin ? 2 : 1` を原子的に設定してテーブルへ登録します。切断と競合した場合は、その場でクォータとバッキングを破棄します。

## なぜ対話型トランザクションは Experimental / Opt-in なのか

対話型トランザクション（`rpc.tx.begin` 〜 `commit` / `rollback`）は、複数 IPC 往復の間ホストの書き込みゲートを単一セッションが占有します。ゲスト側のイベントコールバック競合、アイドル期限競合、キャンセル入れ違いなど、構造的に複雑な状態遷移が発生しやすく、VS Code Extension Host・Figma Plugin API・LSP など多くのプラグイン基盤も採用していません。

一方、バッチトランザクション（`rpc.batch_transaction`）は 1 往復で完結し、ロック保持時間が短く、途中失敗時の Undo と `TransactionLeaseTracker` による共有メモリ回収が単純明快です。そのため `vivarium-cpp` はバッチトランザクションを主経路として常時有効にし、対話型トランザクションを `allow_interactive_transactions = false` 既定の実験的（Experimental / Opt-in）機能として切り出しています。
