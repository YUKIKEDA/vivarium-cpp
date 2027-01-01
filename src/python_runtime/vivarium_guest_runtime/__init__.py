"""VivariumSharp の依存ゼロ Python ゲストランタイムパッケージ。"""

# 例外階層・通信ランタイム・共有メモリ公開シンボルを単一名前空間から再エクスポートする。
from ._errors import (
    VivariumAuthError,
    VivariumCancelledError,
    VivariumConnectionError,
    VivariumDomainError,
    VivariumError,
    VivariumHostError,
    VivariumInvalidParamsError,
    VivariumMethodNotFoundError,
    VivariumRpcError,
    VivariumSharedMemoryError,
    VivariumTransactionError,
    VivariumValidationError,
    raise_for_rpc_error,
)
from ._runtime import (
    AsyncTransactionContext,
    EventCallback,
    ProgressCallback,
    RpcConnection,
    TransactionContext,
    discover_sessions,
    resolve_connection,
)
from ._shm import BlobRef, SharedBlob, SharedTensor, TensorRef

# 外部向け公開 API と ty / ruff の未使用インポート判定を一致させる。
__all__ = [
    "AsyncTransactionContext",
    "BlobRef",
    "EventCallback",
    "ProgressCallback",
    "RpcConnection",
    "SharedBlob",
    "SharedTensor",
    "TensorRef",
    "TransactionContext",
    "VivariumAuthError",
    "VivariumCancelledError",
    "VivariumConnectionError",
    "VivariumDomainError",
    "VivariumError",
    "VivariumHostError",
    "VivariumInvalidParamsError",
    "VivariumMethodNotFoundError",
    "VivariumRpcError",
    "VivariumSharedMemoryError",
    "VivariumTransactionError",
    "VivariumValidationError",
    "discover_sessions",
    "raise_for_rpc_error",
    "resolve_connection",
]
