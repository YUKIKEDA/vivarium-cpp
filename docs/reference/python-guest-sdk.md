# Python ゲスト SDK リファレンス

`vivarium::Contract::export_python_sdk()` が出力するパッケージは、外部 PyPI 依存ゼロの Python 3.11+ コードです（`py.typed` 同梱、`ruff` / 3 OS `ty check --error-on-warning` 準拠）。

## 接続・探索関数

- `connect(*, endpoint=None, token=None, pid=None, window_title=None, session_base_dir=None) -> Client`
  環境変数（`<ENV_PREFIX>_PIPE` / `<ENV_PREFIX>_TOKEN`）またはディスカバリ JSON から接続を確立し、同期 `Client` を返します。
- `await connect_async(*, endpoint=None, token=None, pid=None, window_title=None, session_base_dir=None) -> AsyncClient`
  `asyncio` 向けの非同期 `AsyncClient` を返します。
- `discover_sessions(*, window_title=None, session_base_dir=None) -> list[dict[str, Any]]`
  稼働中ホストのセッション情報一覧を返します。

## Client / AsyncClient

- 契約に登録された名前空間・メソッドがそのまま型付きメソッドとして生成されます。
- 全 RPC メソッドは任意の `on_progress: ProgressCallback | None` 引数（および `timeout`）を受け取れます。
- `transaction(label: str, *, interactive: bool = False)` — コンテキストマネージャを返します（同期 `with` / 非同期 `async with`）。
  既定の `interactive=False` はバッチトランザクション、`interactive=True` はホストが Opt-in している場合のみ許可される実験的対話型トランザクションです。
- `open_blob(ref: BlobRef) -> SharedBlob` / `open_tensor(ref: TensorRef) -> SharedTensor` — 共有メモリビューを開きます。
- `alloc_blob(byte_length: int, *, read_only: bool = False) -> SharedBlob` / `alloc_tensor(shape: list[int] | tuple[int, ...], dtype: str = "f32", *, read_only: bool = False) -> SharedTensor` — セッション所有リースを確保し、開いたビューを返します。
- `add_event_listener(callback: EventCallback) -> Callable[[], None]` — ブロードキャストイベント購読を登録し、解除関数を返します。
- `close()` / `await aclose()` — 接続とバックグラウンド解放スレッドを停止します。

## SharedBlob / SharedTensor

- `as_memoryview()` — 標準 `memoryview` を返します（`bf16` は標準書式が存在しないため `VivariumSharedMemoryError(-32005)` を送出します。`__dlpack__()` を使用してください）。
- `__array_interface__` / `as_numpy()` — NumPy の `np.asarray(view)` でゼロコピー参照されます（`bf16` は標準 NumPy 非対応のため `VivariumSharedMemoryError(-32005)` を送出します。`__dlpack__()` を使用してください）。
- `__dlpack__()` / `__dlpack_device__()` — PyTorch / JAX / CuPy の `from_dlpack(view)` でゼロコピー参照されます。
- `flush()` — 書き込み内容を OS マッピングへフラッシュします。
- `close()` — リースを解放します（外部ビュー生存時は `BufferError` を捕捉し専用スレッドへ遅延解放）。

## 例外階層

基底クラスは `VivariumError` です。

| 例外クラス | 対応コード | 用途 |
| --- | --- | --- |
| `VivariumConnectionError` | — | IPC 接続・切断エラー |
| `VivariumAuthError` | `-32001` | 認証失敗 |
| `VivariumValidationError` | `-32002` | 入力・応答検証エラー |
| `VivariumDomainError` | `-32002` | `Throws<T>` で宣言された型付きドメインエラー基底 |
| `VivariumCancelledError` | `-32003` | 協調キャンセルまたはタイムアウト |
| `VivariumTransactionError` | `-32004` | トランザクション失敗・ロールバック・対話型無効化拒否 |
| `VivariumSharedMemoryError` | `-32005` | 共有メモリ検証・クォータ違反 |
| `VivariumInvalidParamsError` | `-32602` | パラメータ形式不正 |
| `VivariumMethodNotFoundError` | `-32601` | 未定義メソッド |
| `VivariumHostError` | `-32603` | ホスト内部エラー |
