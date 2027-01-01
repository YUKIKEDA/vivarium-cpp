# vivarium-cpp ドキュメント

`vivarium-cpp` は、C++23 デスクトップアプリケーションにアウトオブプロセスの Python 3.11+ プラグイン基盤を組み込むためのライブラリです。

目的に応じて以下の 4 区分から参照してください。

- **Tutorials**: 最初から動くアプリを組み立てて使い方を学びます。
- **How-to Guides**: 特定の課題（UI スレッド統合、トランザクション、DLPack 共有メモリ、CPython 同梱など）の手順だけを確認します。
- **Reference**: 公開 C++23 API、生成 Python SDK、ワイヤプロトコルの仕様を引きます。
- **Explanation**: 設計判断、並行制御、メモリ安全性、セキュリティ境界の背景を理解します。

```{toctree}
:maxdepth: 2
:caption: Tutorials（学習）

tutorials/getting-started
tutorials/gui-event-loop-studio
```

```{toctree}
:maxdepth: 2
:caption: How-to Guides（手順）

how-to/ui-thread-marshaling
how-to/transactions-and-rollback
how-to/zero-copy-tensors-dlpack
how-to/supervise-and-stream-scripts
how-to/bundle-portable-cpython
how-to/attach-vscode-jupyter
```

```{toctree}
:maxdepth: 2
:caption: Reference（仕様）

reference/cpp-contract-and-schema
reference/cpp-host-and-context
reference/cpp-shared-memory
reference/cpp-errors-and-python
reference/python-guest-sdk
reference/wire-protocol-and-type-mapping
```

```{toctree}
:maxdepth: 2
:caption: Explanation（設計解説）

explanation/architecture-overview
explanation/compile-time-schema-and-concepts
explanation/concurrency-and-shared-memory
explanation/security-and-isolation
```
