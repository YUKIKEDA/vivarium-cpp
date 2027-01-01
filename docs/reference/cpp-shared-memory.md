# C++ API リファレンス: SharedMemory

対象ヘッダ: `vivarium/shared_memory.hpp`

利用手順は [共有メモリテンソルと DLPack を使う](../how-to/zero-copy-tensors-dlpack.md)、設計詳細は [並行制御・順序保証・共有メモリ](../explanation/concurrency-and-shared-memory.md) を参照してください。

## テンソル要素型

### DType

```{doxygenenum} vivarium::DType
```

### Float16 / BFloat16

```{doxygenstruct} vivarium::Float16
:members:
```

```{doxygenstruct} vivarium::BFloat16
:members:
```

- `DTypeOf` — C++ 数値型（`Float16`、`BFloat16`、`float`、`double`、`int8_t`〜`uint64_t`、`bool`）から `DType` を導出する特性テンプレートです。
- `dtype_wire_name(DType dtype)` — `"f32"` などのワイヤ名を返します。
- `parse_dtype(std::string_view name)` — ワイヤ名から `DType` を解析します。
- `dtype_byte_size(DType dtype)` — 1 要素あたりのバイト数を返します。

## 記述子型

### BlobRef

```{doxygenstruct} vivarium::BlobRef
:members:
```

### TensorRef

```{doxygenstruct} vivarium::TensorRef
:members:
```

## ビュー型（RAII / move-only）

### SharedBlob

```{doxygenclass} vivarium::SharedBlob
:members:
```

### SharedTensor

```{doxygenclass} vivarium::SharedTensor
:members:
```

## SharedMemoryManager

```{doxygenclass} vivarium::SharedMemoryManager
:members:
```
