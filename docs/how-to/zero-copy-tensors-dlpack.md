# 共有メモリテンソルと DLPack を使う

`vivarium-cpp` は `1 リース = 1 OS マッピング`（Windows Named Mapping / POSIX `0600` ファイル `mmap`）により、数 MiB〜数百 MiB の配列データを JSON 変換なしで C++23 と Python の間でやり取りします。

## 1. C++23 ホストでテンソルを確保・検証する

ハンドラ引数に `vivarium::RequestContext&` を宣言し、`alloc_tensor<T>` と `pin_tensor<T>` を呼び出します。

```cpp compile
#include <algorithm>
#include <cstdint>
#include <numeric>

#include "vivarium/vivarium.hpp"

void register_tensor_ops(vivarium::Contract& contract) {
    contract.query(
        "tensor.alloc_f32",
        [](vivarium::RequestContext& ctx, std::int64_t count, float fill) {
            const std::int64_t shape[1] = {count};
            auto tensor = ctx.alloc_tensor<float>(shape);
            std::fill(tensor.span().begin(), tensor.span().end(), fill);
            tensor.flush();
            return tensor.descriptor();
        },
        vivarium::Arg<std::int64_t>("count", "要素数。"),
        vivarium::Arg<float>("fill", 0.0f, "初期値。"),
        vivarium::Doc("float32 テンソルを確保して初期化します。"));

    contract.query(
        "tensor.sum_f32",
        [](vivarium::RequestContext& ctx, const vivarium::TensorRef& ref) {
            auto tensor = ctx.pin_tensor<float>(ref);
            auto values = tensor.read_only_span();
            return std::accumulate(values.begin(), values.end(), 0.0);
        },
        vivarium::Arg<vivarium::TensorRef>("tensor", "合計対象テンソル記述子。"),
        vivarium::Doc("ゼロコピーでテンソル要素の合計値を計算します。"));
}
```

- `pin_tensor<T>` / `pin_blob` はゲストから届いた `TensorRef` / `BlobRef` の `map_path`・`map_kind`・`read_only` をホスト正本情報で正規化します。`read_only = true` のリースを `false` に格下げすることはできません。
- C++ 側の `SharedTensor<T>` は `std::span<T>` を安全に公開するため C 連続（row-major）レイアウトを要求します。
- `Host::alloc_blob` / `Host::alloc_tensor` で `owner_session_id = 0`（ホスト所有）として確保したリースは、不要になったら `Host::release_lease(lease_id)` で解放してください。

## 2. Python 側でゼロコピー参照する

Python ゲスト SDK の `open_tensor` は外部 PyPI パッケージなしで `memoryview`、`__array_interface__`、および DLPack カプセル（`__dlpack__` / `__dlpack_device__`）を提供します。

```python
tref = app.tensor.alloc_f32(count=1024, fill=2.5)
with app.open_tensor(tref) as view:
    mv = view.as_memoryview()
    mv[0] = 10.5
    del mv
    view.flush()
    total = app.tensor.sum_f32(tensor=tref)
```

NumPy や PyTorch がインストールされている環境では、同じ `view` からコピーなしで相互運用できます。

```python
import numpy as np
import torch

with app.open_tensor(tref) as view:
    arr = np.asarray(view)
    tensor = torch.from_dlpack(view)
    arr[0] = 42.0
    view.flush()
```

`memoryview` や外部フレームワークのビューが残っている間に `with` ブロックを抜けると、`BufferError` を捕捉してバックグラウンド専用スレッドへ解放を遅延させます。参照が消滅したタイミングで安全に `rpc.shm.release` が送られます。

## 3. クォータ上限を設定する

`HostOptions` で 1 セッションおよびホスト全体の上限を設定できます。

- `max_leases_per_session`（既定 `1024`、0 バイト仮想リースを含む）
- `max_shm_bytes_per_session`（既定 `0` = 無制限）
- `max_total_shm_bytes`（既定 `0` = 無制限）

API 仕様は [共有メモリリファレンス](../reference/cpp-shared-memory.md)、3 フェーズ確保の仕組みは [並行制御・順序保証・共有メモリ](../explanation/concurrency-and-shared-memory.md) を参照してください。
