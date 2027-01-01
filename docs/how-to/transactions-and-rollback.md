# トランザクションとロールバックを使う

`vivarium-cpp` は 2 種類のトランザクションを持ちます。

- **バッチトランザクション（推奨・常に有効）**: 複数コマンドを 1 回の RPC 往復（`rpc.batch_transaction`）で原子実行します。
- **対話型トランザクション（Experimental / Opt-in）**: `rpc.tx.begin` から `commit` / `rollback` まで複数往復にまたがってホストのロックを占有します。既定値は `allow_interactive_transactions = false` です。

## 1. バッチトランザクションで Undo 履歴をまとめる

C++ 側で `vivarium::TransactionHandler` を実装し、`vivarium::Host` コンストラクタの第 3 引数へ渡します。

```cpp compile
#include <cstdint>
#include <string>
#include <vector>

#include "vivarium/vivarium.hpp"

class UndoState final : public vivarium::TransactionHandler {
  public:
    void begin(std::uint64_t, const std::string&) override { snapshot_ = items_; }

    void commit(std::uint64_t) override {
        history_.push_back(snapshot_);
        snapshot_.clear();
    }

    void rollback(std::uint64_t) override {
        items_ = snapshot_;
        snapshot_.clear();
    }

  private:
    std::vector<std::string> items_;
    std::vector<std::string> snapshot_;
    std::vector<std::vector<std::string>> history_;
};
```

Python 側では `with app.transaction("...")` ブロック内でコマンドを呼びます。`asyncio` では `async with aapp.transaction("...")` を使います。

```python
with app.transaction("RenameItems"):
    app.note.add(text="one")
    app.note.add(text="two")
```

途中で例外が発生すると、ホストは `rollback()` を呼び出し、そのトランザクション内で `RequestContext::alloc_blob` / `alloc_tensor` により確保した共有メモリリースも `TransactionLeaseTracker` 経由で自動解放します。

バッチトランザクション内ではクエリ呼び出しは拒否されます（`-32004 TransactionAborted`）。1 バッチあたりの最大コマンド数は `HostOptions::max_batch_commands`（既定 `4096`）で制御します。

## 2. 対話型トランザクションを有効化する（Experimental / Opt-in）

Python 側の途中計算結果（クエリ結果や NumPy 計算）を見ながら次のコマンドを発行する必要がある場合のみ、明示的に Opt-in します。

```{warning}
対話型トランザクションは実験的機能（Experimental）です。1 つのゲストセッションがコミットまたはタイムアウトするまで、ホストの書き込みゲートを専有します。バッチトランザクションで代替できる場合はバッチを使用してください。
```

```cpp compile
#include <chrono>

#include "vivarium/vivarium.hpp"

void enable_interactive_tx(vivarium::HostOptions& options) {
    options.allow_interactive_transactions = true;
    options.interactive_transaction_timeout = std::chrono::seconds(15);
}
```

Python 側では `interactive=True` を指定します。

```python
with app.transaction("InteractiveEdit", interactive=True):
    item = app.note.add(text="draft")
    current = app.note.list()
    assert len(current) >= 1
```

## 3. タイムアウト時の挙動

- `interactive_transaction_timeout`（既定 30 秒）を超過すると、単調増加クロックで監視しているコーディネーターが自動的に `rollback()` を実行し、所有権を解放します。
- 期限切れ後に同じセッションが送った後続コマンドは `-32004 TransactionAborted` で拒否されます。新規 `rpc.tx.begin` または `rpc.tx.rollback` で状態をリセットしてください。
- 設計背景とバッチを優先する理由は [並行制御・順序保証・共有メモリ](../explanation/concurrency-and-shared-memory.md) を参照してください。
