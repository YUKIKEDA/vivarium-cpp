"""VivariumSharp Python ゲスト SDK の例外階層定義。"""

from __future__ import annotations

from typing import Any


class VivariumError(Exception):
    """VivariumSharp Python クライアント例外の基底クラス。"""


class VivariumRpcError(VivariumError):
    """ホストから返却された構造化 JSON-RPC 2.0 エラー。

    Attributes:
        code: JSON-RPC 2.0 数値エラーコード。
        message: ホストが返却したエラーメッセージ。
        data: ``error.data`` に格納された任意の構造化データ。
    """

    def __init__(self, code: int, message: str, data: Any = None) -> None:
        super().__init__(f"[{code}] {message}")
        self.code = code
        self.message = message
        self.data = data


class VivariumAuthError(VivariumRpcError):
    """ハンドシェイク認証失敗（-32001）。"""


class VivariumValidationError(VivariumRpcError):
    """バリデーション失敗（-32002）。"""


class VivariumCancelledError(VivariumRpcError):
    """協調キャンセル（-32003）。"""


class VivariumTransactionError(VivariumRpcError):
    """トランザクション失敗またはロールバック（-32004）。"""


class VivariumSharedMemoryError(VivariumRpcError):
    """共有メモリ確保・クォータ・所有権・DLPack 検証エラー（-32005）。"""


class VivariumMethodNotFoundError(VivariumRpcError):
    """未知のメソッド呼び出し（-32601）。"""


class VivariumInvalidParamsError(VivariumRpcError):
    """パラメータ不正（-32602）。"""


class VivariumHostError(VivariumRpcError):
    """ホスト内部の未処理エラー（-32603）。"""


class VivariumConnectionError(VivariumError):
    """IPC 接続またはセッションディスカバリ失敗。"""


class VivariumDomainError(VivariumValidationError):
    """契約で宣言された型付きドメインエラーの基底クラス。

    Attributes:
        detail: ``error.data`` から復元された型付きエラー詳細。
    """

    def __init__(self, message: str, detail: Any, data: Any = None) -> None:
        # 型付きドメインエラーは -32002 番上に載せて汎用検証エラーと統一する。
        super().__init__(-32002, message, data)
        self.detail = detail


def raise_for_rpc_error(code: int, message: str, data: Any = None) -> VivariumRpcError:
    """JSON-RPC エラーコードに対応する例外インスタンスを生成する。

    Args:
        code: ホストから返却された数値エラーコード。
        message: エラーメッセージ。
        data: 任意の ``error.data`` ペイロード。

    Returns:
        ``code`` に対応する ``VivariumRpcError`` サブクラス。
    """
    # 既知コードのみ専用サブクラスへ振り分け、拡張コードは基底クラスに落とす。
    if code == -32001:
        return VivariumAuthError(code, message, data)
    if code == -32002:
        return VivariumValidationError(code, message, data)
    if code == -32003:
        return VivariumCancelledError(code, message, data)
    if code == -32004:
        return VivariumTransactionError(code, message, data)
    if code == -32005:
        return VivariumSharedMemoryError(code, message, data)
    if code == -32601:
        return VivariumMethodNotFoundError(code, message, data)
    if code == -32602:
        return VivariumInvalidParamsError(code, message, data)
    if code == -32603:
        return VivariumHostError(code, message, data)
    return VivariumRpcError(code, message, data)
