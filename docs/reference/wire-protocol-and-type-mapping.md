# ワイヤプロトコルと型対応表

## フレーミング

全メッセージは UTF-8 エンコードされた JSON-RPC 2.0 オブジェクトを LSP 形式のヘッダーで包んで送受信します。

```text
Content-Length: <byte-length>\r\n
\r\n
<utf-8 json body>
```

- 重複 `Content-Length` ヘッダー、上限超過ヘッダー（`16 KiB`）、上限超過本文（既定 `64 MiB`）は即時拒否されます。
- 非 JSON 本文でも、ルート直下の `"id"` トークンをキー順序非依存で救出してエラー応答を返します。

## 組み込み制御メソッド

| メソッド | 方向 | 説明 |
| --- | --- | --- |
| `rpc.handshake` | Guest → Host | 接続直後に必須。256-bit トークンを定数時間比較します。 |
| `rpc.ping` | Guest → Host | 疎通確認（バイパスレーン）。 |
| `rpc.shm.alloc` | Guest → Host | セッション所有 Blob / Tensor リースの確保（バイパスレーン）。 |
| `rpc.shm.release` | Guest → Host | セッション所有リースの解放（所有者一致必須、バイパスレーン）。 |
| `rpc.batch_transaction` | Guest → Host | 複数コマンドの 1 往復原子実行。 |
| `rpc.tx.begin` / `commit` / `rollback` | Guest → Host | 実験的対話型トランザクション制御（既定無効）。 |
| `$/cancelRequest` | Guest → Host | 実行中リクエストの `std::stop_source` 協調キャンセル通知。 |
| `$/progress` | Host → Guest | 進捗率（`0.0..1.0` にクランプ）と任意メッセージ通知。 |
| `rpc.event` | Host → Guest | トピック付きブロードキャスト通知。 |

## 型対応表（C++23 ⇔ JSON ⇔ Python）

| C++23 | JSON ワイヤ | Python 3.11+ |
| --- | --- | --- |
| `bool` | `true` / `false` | `bool` |
| `int8_t` 〜 `int64_t` / `uint8_t` 〜 `uint64_t` | integer | `int` |
| `float` / `double`（非有限値は拒否） | number | `float` |
| `std::string` | string | `str` |
| `vivarium::Bytes` | 厳密 Base64 string | `bytes` |
| `vivarium::BlobRef` | object | `BlobRef` |
| `vivarium::TensorRef` | object | `TensorRef` |
| `std::optional<T>` | `T` または `null` | `T \| None` |
| `std::vector<T>` | array | `list[T]` |
| `std::map<std::string, T>` / `std::unordered_map<std::string, T>` | object | `dict[str, T]` |
| `VIVARIUM_REGISTER_ENUM` | string | `StrEnum` |
| `VIVARIUM_REGISTER_STRUCT` | object | `@dataclass(slots=True)` |
| `VIVARIUM_REGISTER_UNION` | discriminated object | `TypeAlias` + dataclass バリアント |

`char`、`void*`、`std::set<T>`、未登録構造体は `vivarium::Serializable<T>` によりコンパイル時に拒否されます。

## エラーコード一覧

| コード | `ErrorCode` | 意味 |
| --- | --- | --- |
| `-32700` | `ParseError` | JSON 解析エラー |
| `-32600` | `InvalidRequest` | 不正フレーム、重複実行中 `id` |
| `-32601` | `MethodNotFound` | 未定義メソッド |
| `-32602` | `InvalidParams` | 型不一致、必須引数欠落、範囲外整数、不正 Base64 |
| `-32603` | `InternalError` | ホスト内部エラー |
| `-32001` | `Unauthorized` | 未認証・トークン不一致・同時接続上限 |
| `-32002` | `ValidationError` | 入力検証エラー・型付きドメインエラー |
| `-32003` | `OperationCancelled` | 協調キャンセルまたはタイムアウト |
| `-32004` | `TransactionAborted` | Tx 失敗・ロールバック・対話型 Tx 無効化拒否 |
| `-32005` | `SharedMemoryError` | 共有メモリ確保・境界・アラインメント・クォータ違反 |
