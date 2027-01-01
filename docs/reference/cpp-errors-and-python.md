# C++ API リファレンス: Errors と Python プロビジョナ

対象ヘッダ: `vivarium/errors.hpp`、`vivarium/python.hpp`、`vivarium/vivarium.hpp`

手順は [ポータブル CPython を解決・自動同梱する](../how-to/bundle-portable-cpython.md) を参照してください。

## エラーコードと例外階層

### ErrorCode

```{doxygenenum} vivarium::ErrorCode
```

### Error

```{doxygenstruct} vivarium::Error
:members:
```

### VivariumException

```{doxygenclass} vivarium::VivariumException
:members:
```

### RpcException

```{doxygenclass} vivarium::RpcException
:members:
```

### DomainException

```{doxygenclass} vivarium::DomainException
:members:
```

## CPython 解決・同梱 API

### PythonDistribution / PythonArchiveFormat

```{doxygenenum} vivarium::PythonDistribution
```

```{doxygenenum} vivarium::PythonArchiveFormat
```

### PythonBundleEntry

```{doxygenstruct} vivarium::PythonBundleEntry
:members:
```

### PythonResolution

```{doxygenstruct} vivarium::PythonResolution
:members:
```

### PythonBundleOptions

```{doxygenstruct} vivarium::PythonBundleOptions
:members:
```

### 関数一覧

- `python_bundle_manifest()` — 内蔵マニフェスト全 16 エントリ（CPython `3.14.11` / `3.15.3`）を返します。
- `detect_host_rid()` — 実行環境の RID（`win-x64`、`win-arm64`、`linux-x64`、`linux-arm64`、`osx-x64`、`osx-arm64`）を返します。
- `find_python_bundle_entry(version, distribution, rid)` — 条件に一致するマニフェストエントリを検索します。
- `resolve_python(explicit_executable, app_base_dir)` — 明示パス → 同梱ディレクトリ → `PATH` の順で Python 3.11+ を探索・検証します（キャッシュ付き）。
- `ensure_python_bundle(options)` — 検証付きダウンロード・展開・Windows `._pth` ブリッジ設定を行います。
- `extract_archive_safe(archive_path, destination_dir, max_extracted_bytes)` — パストラバーサル・symlink 脱出・サイズ上限検査付きで展開します。
- `compute_file_sha256(file_path)` — 内蔵 FIPS 180-4 SHA-256 を小文字 64 文字 hex で計算します。
- `VIVARIUM_API` — 共有ライブラリ（`BUILD_SHARED_LIBS=ON`）構築時にシンボル可視性を制御するマクロです。
- `VIVARIUM_EXCEPTION_API` — POSIX 共有ライブラリ（`-fvisibility=hidden`）構築時に例外および多態クラスの RTTI / typeinfo を公開するマクロです。
