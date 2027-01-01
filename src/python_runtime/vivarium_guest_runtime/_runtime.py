"""vivarium-cpp Python ゲスト SDK 通信ランタイム（外部 PyPI 依存ゼロ）。"""

from __future__ import annotations

import asyncio
import concurrent.futures
import contextlib
import contextvars
import ctypes
import getpass
import inspect
import json
import logging
import os
import queue
import socket
import subprocess
import sys
import tempfile
import threading
import time
import weakref
from collections.abc import Callable
from datetime import UTC, datetime
from pathlib import Path
from types import TracebackType
from typing import Any, Protocol, Self

from ._errors import (
    VivariumConnectionError,
    VivariumSharedMemoryError,
    VivariumTransactionError,
    raise_for_rpc_error,
)
from ._shm import BlobRef, SharedBlob, SharedTensor, TensorRef

PROTOCOL_VERSION = "1.0"
_logger = logging.getLogger(__name__)
DEFAULT_MAX_FRAME_BYTES = 64 * 1024 * 1024
MAX_HEADER_BYTES = 16 * 1024
DEFAULT_MAX_BUFFERED_EVENTS = 4096
ProgressCallback = Callable[[float, str], None]
EventCallback = Callable[[str, Any], None]
_WIN32_KERNEL32_CACHE: Any = None
_WIN32_KERNEL32_LOCK = threading.Lock()


def _get_win32_kernel32() -> Any:
    """スレッドローカル GetLastError を保持する専用 kernel32 ハンドルを返す。

    Returns:
        設定済みの ``ctypes.WinDLL('kernel32', use_last_error=True)``。
    """
    global _WIN32_KERNEL32_CACHE
    if sys.platform != "win32":
        raise VivariumConnectionError("Windows 専用 API が非 Windows 環境で呼び出されました。")
    with _WIN32_KERNEL32_LOCK:
        if _WIN32_KERNEL32_CACHE is not None:
            return _WIN32_KERNEL32_CACHE
        # グローバル windll を汚染しないよう専用インスタンスを生成する。
        k32 = ctypes.WinDLL("kernel32", use_last_error=True)
        k32.OpenProcess.argtypes = [ctypes.c_uint32, ctypes.c_int, ctypes.c_uint32]
        k32.OpenProcess.restype = ctypes.c_void_p
        k32.GetExitCodeProcess.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_uint32)]
        k32.GetExitCodeProcess.restype = ctypes.c_int
        k32.CreateFileW.argtypes = [
            ctypes.c_wchar_p,
            ctypes.c_uint32,
            ctypes.c_uint32,
            ctypes.c_void_p,
            ctypes.c_uint32,
            ctypes.c_uint32,
            ctypes.c_void_p,
        ]
        k32.CreateFileW.restype = ctypes.c_void_p
        k32.CreateEventW.argtypes = [
            ctypes.c_void_p,
            ctypes.c_int,
            ctypes.c_int,
            ctypes.c_wchar_p,
        ]
        k32.CreateEventW.restype = ctypes.c_void_p
        k32.CloseHandle.argtypes = [ctypes.c_void_p]
        k32.CloseHandle.restype = ctypes.c_int
        k32.SetEvent.argtypes = [ctypes.c_void_p]
        k32.SetEvent.restype = ctypes.c_int
        k32.ResetEvent.argtypes = [ctypes.c_void_p]
        k32.ResetEvent.restype = ctypes.c_int
        k32.CancelIoEx.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
        k32.CancelIoEx.restype = ctypes.c_int
        k32.WaitForMultipleObjects.argtypes = [
            ctypes.c_uint32,
            ctypes.POINTER(ctypes.c_void_p),
            ctypes.c_int,
            ctypes.c_uint32,
        ]
        k32.WaitForMultipleObjects.restype = ctypes.c_uint32
        k32.ReadFile.argtypes = [
            ctypes.c_void_p,
            ctypes.c_void_p,
            ctypes.c_uint32,
            ctypes.POINTER(ctypes.c_uint32),
            ctypes.POINTER(_Overlapped),
        ]
        k32.ReadFile.restype = ctypes.c_int
        k32.WriteFile.argtypes = [
            ctypes.c_void_p,
            ctypes.c_void_p,
            ctypes.c_uint32,
            ctypes.POINTER(ctypes.c_uint32),
            ctypes.POINTER(_Overlapped),
        ]
        k32.WriteFile.restype = ctypes.c_int
        k32.GetOverlappedResult.argtypes = [
            ctypes.c_void_p,
            ctypes.POINTER(_Overlapped),
            ctypes.POINTER(ctypes.c_uint32),
            ctypes.c_int,
        ]
        k32.GetOverlappedResult.restype = ctypes.c_int
        k32.WaitNamedPipeW.argtypes = [ctypes.c_wchar_p, ctypes.c_uint32]
        k32.WaitNamedPipeW.restype = ctypes.c_int
        k32.GetProcessTimes.argtypes = [
            ctypes.c_void_p,
            ctypes.POINTER(_WinFileTime),
            ctypes.POINTER(_WinFileTime),
            ctypes.POINTER(_WinFileTime),
            ctypes.POINTER(_WinFileTime),
        ]
        k32.GetProcessTimes.restype = ctypes.c_int
        _WIN32_KERNEL32_CACHE = k32
        return k32


def _is_process_alive(pid: int) -> bool:
    """指定 PID の OS プロセスが生存中かどうか確認する。

    Args:
        pid: 対象プロセス ID。

    Returns:
        生存中と判定された場合 ``True``。
    """
    if pid <= 0:
        return False
    if sys.platform == "win32":
        k32 = _get_win32_kernel32()
        handle = k32.OpenProcess(0x1000, False, pid)
        if not handle:
            return False
        try:
            code = ctypes.c_uint32(0)
            ok = k32.GetExitCodeProcess(handle, ctypes.byref(code))
            return bool(ok and code.value == 259)
        finally:
            k32.CloseHandle(handle)
    try:
        os.kill(pid, 0)
        return True
    except PermissionError:
        return True
    except OSError:
        return False


def _process_start_time(pid: int) -> int | None:
    """PID 再利用の誤検出を防ぐためプロセスの起動時刻トークンを取得する。

    Args:
        pid: 対象プロセス ID。

    Returns:
        正の起動時刻トークン。取得不可環境では ``None``。
    """
    if pid <= 0:
        return None
    if sys.platform == "win32":
        # 毎回 WinDLL を生成せずキャッシュ済み kernel32 ハンドルを再利用する。
        k32 = _get_win32_kernel32()
        handle = k32.OpenProcess(0x1000, False, pid)
        if not handle:
            return None
        try:
            creation = _WinFileTime()
            exit_ft = _WinFileTime()
            kernel_ft = _WinFileTime()
            user_ft = _WinFileTime()
            ok = k32.GetProcessTimes(
                handle,
                ctypes.byref(creation),
                ctypes.byref(exit_ft),
                ctypes.byref(kernel_ft),
                ctypes.byref(user_ft),
            )
            if not ok:
                return None
            return (int(creation.dwHighDateTime) << 32) | int(creation.dwLowDateTime)
        finally:
            k32.CloseHandle(handle)
    if sys.platform.startswith("linux"):
        try:
            stat = Path(f"/proc/{pid}/stat").read_text(encoding="ascii", errors="ignore")
            rparen = stat.rfind(")")
            if rparen < 0:
                return None
            fields = stat[rparen + 2 :].split()
            return int(fields[19]) if len(fields) > 19 else None
        except (OSError, ValueError):
            return None
    if sys.platform == "darwin":
        try:
            proc = subprocess.run(
                ["/bin/ps", "-o", "lstart=", "-p", str(pid)],
                env={"LC_ALL": "C", "TZ": "UTC"},
                capture_output=True,
                text=True,
                timeout=2.0,
                check=False,
            )
            raw = proc.stdout.strip()
            if proc.returncode != 0 or not raw:
                return None
            dt = datetime.strptime(raw, "%a %b %d %H:%M:%S %Y").replace(tzinfo=UTC)
            return int(dt.timestamp())
        except (OSError, ValueError, subprocess.SubprocessError):
            return None
    return None


def _sanitize_segment(raw: str) -> str:
    """パスに安全な ASCII 識別子へ正規化する。

    Args:
        raw: 元のフォルダ名または識別子文字列。

    Returns:
        安全化された文字列。
    """
    if not raw:
        return "_"
    safe = "".join(ch if (ch.isascii() and (ch.isalnum() or ch in "-_.")) else "_" for ch in raw)
    if all(ch == "." for ch in safe):
        return "_" * len(safe)
    return safe


def _session_dir(
    app_folder: str,
    session_base_dir: str | os.PathLike[str] | None = None,
) -> Path:
    """ホスト側のセッションディスカバリディレクトリを算出する。

    Args:
        app_folder: アプリケーション固有のフォルダ名。
        session_base_dir: OS 既定ディレクトリを上書きするルートパス。

    Returns:
        セッション JSON ファイルを格納するディレクトリパス。
    """
    safe_folder = _sanitize_segment(app_folder)
    if session_base_dir is not None:
        if sys.platform == "win32":
            return Path(session_base_dir) / "sessions" / safe_folder
        safe_user = _sanitize_segment(getpass.getuser())
        return Path(session_base_dir) / f"vivarium-{safe_user}" / "sessions" / safe_folder
    if sys.platform == "win32":
        base = Path(os.environ.get("LOCALAPPDATA") or tempfile.gettempdir())
        return base / "Vivarium" / "sessions" / safe_folder
    xdg = os.environ.get("XDG_RUNTIME_DIR", "")
    if xdg:
        return Path(xdg) / "vivarium" / "sessions" / safe_folder
    safe_user = _sanitize_segment(getpass.getuser())
    return Path(tempfile.gettempdir()) / f"vivarium-{safe_user}" / "sessions" / safe_folder


def _started_at_epoch(raw: Any) -> float:
    """ISO-8601 の ``startedAt`` 文字列を UTC エポック秒へ変換する。

    Args:
        raw: セッション JSON に記録された ``startedAt`` 値。

    Returns:
        UTC エポック秒。解析不能な場合は ``0.0``。
    """
    if not isinstance(raw, str) or not raw:
        return 0.0
    try:
        normalized = raw[:-1] + "+00:00" if raw.endswith("Z") else raw
        dt = datetime.fromisoformat(normalized)
        if dt.tzinfo is None:
            dt = dt.replace(tzinfo=UTC)
        return dt.timestamp()
    except ValueError:
        return 0.0


def discover_sessions(
    app_folder: str,
    package_name: str,
    *,
    pid: int | None = None,
    window_title: str | None = None,
    session_base_dir: str | os.PathLike[str] | None = None,
) -> list[dict[str, Any]]:
    """稼働中のホストセッションメタデータ一覧を返す。

    Args:
        app_folder: アプリケーション固有のセッションフォルダ名。
        package_name: 照合する契約パッケージ名。
        pid: 絞り込むホストプロセス ID。
        window_title: 部分一致で絞り込むウィンドウタイトル。
        session_base_dir: セッションディレクトリルートのオーバーライド。

    Returns:
        生存が確認されたセッションメタデータ辞書のリスト。
    """
    sdir = _session_dir(app_folder, session_base_dir=session_base_dir)
    if not sdir.is_dir() or sdir.is_symlink():
        return []
    if hasattr(os, "geteuid"):
        try:
            if sdir.stat().st_uid != os.geteuid():
                return []
        except OSError:
            return []
    found: list[dict[str, Any]] = []
    for path in sorted(sdir.glob("*.json")):
        try:
            info = json.loads(path.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError, ValueError):
            continue
        if not isinstance(info, dict):
            continue
        if info.get("packageName") != package_name:
            continue
        raw_pid = info.get("pid", 0)
        raw_start = info.get("processStartTime")
        if isinstance(raw_pid, bool) or isinstance(raw_start, bool):
            continue
        try:
            rec_pid = int(raw_pid)
            rec_start = int(raw_start or 0)
        except (TypeError, ValueError):
            continue
        if pid is not None and rec_pid != pid:
            continue
        if window_title is not None and window_title not in str(info.get("windowTitle") or ""):
            continue
        if not _is_process_alive(rec_pid):
            with contextlib.suppress(OSError):
                path.unlink()
            continue
        if rec_start > 0:
            cur_start = _process_start_time(rec_pid)
            if cur_start is not None and cur_start > 0:
                if sys.platform == "darwin":
                    if abs(cur_start - rec_start) > 2:
                        with contextlib.suppress(OSError):
                            path.unlink()
                        continue
                elif cur_start != rec_start:
                    with contextlib.suppress(OSError):
                        path.unlink()
                    continue
        found.append(info)
    found.sort(key=lambda item: _started_at_epoch(item.get("startedAt")), reverse=True)
    return found


def resolve_connection(
    env_prefix: str,
    app_folder: str,
    package_name: str,
    endpoint: str | None = None,
    token: str | None = None,
    *,
    pid: int | None = None,
    window_title: str | None = None,
    session_base_dir: str | os.PathLike[str] | None = None,
) -> tuple[str, str]:
    """明示引数 → 環境変数 → セッションディスカバリの順で接続先を解決する。

    Args:
        env_prefix: 環境変数名の接頭辞。
        app_folder: セッションディスカバリ用フォルダ名。
        package_name: 照合する契約パッケージ名。
        endpoint: 明示指定の Named Pipe / Unix ソケットパス。
        token: 明示指定の認証トークン。
        pid: 探索絞り込み用ホスト PID。
        window_title: 探索絞り込み用ウィンドウタイトル。
        session_base_dir: セッションディレクトリルートのオーバーライド。

    Returns:
        ``(endpoint, auth_token)`` のタプル。
    """
    if endpoint is not None or token is not None:
        if not endpoint or not token:
            raise VivariumConnectionError(
                "endpoint と token は両方同時に非空文字列で指定してください。"
            )
        return endpoint, token
    if pid is None and window_title is None and session_base_dir is None:
        env_ep = os.environ.get(f"{env_prefix}_PIPE")
        env_tok = os.environ.get(f"{env_prefix}_TOKEN")
        if env_ep and env_tok:
            return env_ep, env_tok
    sessions = discover_sessions(
        app_folder,
        package_name,
        pid=pid,
        window_title=window_title,
        session_base_dir=session_base_dir,
    )
    if not sessions:
        sdir = _session_dir(app_folder, session_base_dir=session_base_dir)
        raise VivariumConnectionError(
            f"稼働中の '{package_name}' ホストが見つかりません"
            f"（探索先: env {env_prefix}_PIPE および {sdir}）。"
        )
    chosen = sessions[0]
    return str(chosen["endpoint"]), str(chosen["token"])


class _WinFileTime(ctypes.Structure):
    """Win32 ``GetProcessTimes`` 用の ``FILETIME`` 構造体。"""

    _fields_ = [
        ("dwLowDateTime", ctypes.c_uint32),
        ("dwHighDateTime", ctypes.c_uint32),
    ]


class _Overlapped(ctypes.Structure):
    """Win32 非同期 Named Pipe I/O 用の ``OVERLAPPED`` 構造体。"""

    _fields_ = [
        ("Internal", ctypes.c_size_t),
        ("InternalHigh", ctypes.c_size_t),
        ("Offset", ctypes.c_uint32),
        ("OffsetHigh", ctypes.c_uint32),
        ("hEvent", ctypes.c_void_p),
    ]


def _win_last_error() -> int:
    """Win32 のスレッドローカル最終エラーコードを取得する。

    Returns:
        ``ctypes.get_last_error()`` の戻り値。非 Windows 環境では ``0``。
    """
    getter = getattr(ctypes, "get_last_error", None)
    return int(getter()) if getter is not None else 0


class _WinOverlappedPipe:
    """送受信の相互ブロックを避けるオーバーラップ I/O 版 Windows Named Pipe クライアント。"""

    def __init__(self, endpoint: str) -> None:
        k32 = _get_win32_kernel32()
        self._k32 = k32
        invalid_handle = ctypes.c_void_p(-1).value
        deadline = time.monotonic() + 3.0
        handle = None
        while True:
            h = k32.CreateFileW(endpoint, 0x80000000 | 0x40000000, 0, None, 3, 0x40000000, None)
            if h and h != invalid_handle:
                handle = h
                break
            err = _win_last_error()
            if err == 231 and time.monotonic() < deadline:
                k32.WaitNamedPipeW(endpoint, 50)
                continue
            raise VivariumConnectionError(
                f"Named Pipe '{endpoint}' を開けませんでした（Win32 error {err}）。"
            )
        # 読み書きを独立した手動リセットイベントで待機し、close 時は cancel_ev で即解除する。
        cancel_ev = k32.CreateEventW(None, True, False, None)
        read_ev = k32.CreateEventW(None, True, False, None)
        write_ev = k32.CreateEventW(None, True, False, None)
        if not cancel_ev or not read_ev or not write_ev:
            if cancel_ev:
                k32.CloseHandle(cancel_ev)
            if read_ev:
                k32.CloseHandle(read_ev)
            if write_ev:
                k32.CloseHandle(write_ev)
            k32.CloseHandle(handle)
            raise VivariumConnectionError("Win32 イベント作成に失敗しました。")
        self._handle: int | None = int(handle)
        self._cancel_ev = int(cancel_ev)
        self._read_ev = int(read_ev)
        self._write_ev = int(write_ev)
        self._closed = False
        self._active_io = 0
        self._io_cond = threading.Condition()
        self._write_lock = threading.Lock()

    def read_some(self, max_bytes: int = 65536) -> bytes:
        """オーバーラップ I/O で最大 ``max_bytes`` バイトを読み取る。

        Args:
            max_bytes: 1 回の読み取り上限バイト数。

        Returns:
            読み取ったバイト列。切断・キャンセル時は ``b""``。
        """
        with self._io_cond:
            if self._closed or self._handle is None:
                return b""
            handle = self._handle
            self._active_io += 1
        try:
            raw = (ctypes.c_char * max_bytes)()
            ov = _Overlapped()
            ov.hEvent = self._read_ev
            self._k32.ResetEvent(self._read_ev)
            read_n = ctypes.c_uint32(0)
            if self._k32.ReadFile(handle, raw, max_bytes, ctypes.byref(read_n), ctypes.byref(ov)):
                return bytes(raw[: read_n.value])
            err = _win_last_error()
            if err in (109, 995):
                return b""
            if err != 997:
                raise VivariumConnectionError(f"Named Pipe ReadFile 失敗 ({err})")
            handles = (ctypes.c_void_p * 2)(self._read_ev, self._cancel_ev)
            wait = self._k32.WaitForMultipleObjects(2, handles, False, 0xFFFFFFFF)
            if wait != 0 or self._closed:
                self._k32.CancelIoEx(handle, ctypes.byref(ov))
                self._k32.GetOverlappedResult(handle, ctypes.byref(ov), ctypes.byref(read_n), True)
                return b""
            if not self._k32.GetOverlappedResult(
                handle, ctypes.byref(ov), ctypes.byref(read_n), False
            ):
                ov_err = _win_last_error()
                if ov_err in (109, 995):
                    return b""
                raise VivariumConnectionError(f"Named Pipe GetOverlappedResult 失敗 ({ov_err})")
            return bytes(raw[: read_n.value])
        finally:
            with self._io_cond:
                self._active_io -= 1
                if self._active_io == 0:
                    self._io_cond.notify_all()

    def write_all(self, data: bytes) -> None:
        """``_write_lock`` で直列化して ``data`` 全量を送信する。

        Args:
            data: 送信するフレームバイト列。
        """
        with self._write_lock:
            with self._io_cond:
                if self._closed or self._handle is None:
                    raise VivariumConnectionError("Pipe は既に閉じられています。")
                handle = self._handle
                self._active_io += 1
            try:
                offset = 0
                total = len(data)
                while offset < total:
                    if self._closed:
                        raise VivariumConnectionError("書き込み中に Pipe が閉じられました。")
                    chunk = data[offset:]
                    raw = ctypes.create_string_buffer(chunk, len(chunk))
                    ov = _Overlapped()
                    ov.hEvent = self._write_ev
                    self._k32.ResetEvent(self._write_ev)
                    written = ctypes.c_uint32(0)
                    if not self._k32.WriteFile(
                        handle, raw, len(chunk), ctypes.byref(written), ctypes.byref(ov)
                    ):
                        err = _win_last_error()
                        if err != 997:
                            raise VivariumConnectionError(f"Named Pipe WriteFile 失敗 ({err})")
                        handles = (ctypes.c_void_p * 2)(self._write_ev, self._cancel_ev)
                        wait = self._k32.WaitForMultipleObjects(2, handles, False, 0xFFFFFFFF)
                        if wait != 0 or self._closed:
                            self._k32.CancelIoEx(handle, ctypes.byref(ov))
                            self._k32.GetOverlappedResult(
                                handle, ctypes.byref(ov), ctypes.byref(written), True
                            )
                            raise VivariumConnectionError("書き込み中に Pipe が閉じられました。")
                        if not self._k32.GetOverlappedResult(
                            handle, ctypes.byref(ov), ctypes.byref(written), False
                        ):
                            raise VivariumConnectionError(
                                f"Named Pipe write 失敗 ({_win_last_error()})"
                            )
                    offset += written.value
            finally:
                with self._io_cond:
                    self._active_io -= 1
                    if self._active_io == 0:
                        self._io_cond.notify_all()

    def close(self) -> None:
        """進行中 I/O の完了を待ってから全 Win32 ハンドルを安全に閉じる。"""
        with self._io_cond:
            if self._closed:
                return
            self._closed = True
            handle = self._handle
        self._k32.SetEvent(self._cancel_ev)
        if handle is not None:
            self._k32.CancelIoEx(handle, None)
        with self._io_cond:
            while self._active_io > 0:
                self._io_cond.wait()
            self._handle = None
        if handle is not None:
            self._k32.CloseHandle(handle)
        self._k32.CloseHandle(self._cancel_ev)
        self._k32.CloseHandle(self._read_ev)
        self._k32.CloseHandle(self._write_ev)


class _UnixSocketTransport:
    """POSIX ``AF_UNIX`` ストリームソケットトランスポート。"""

    def __init__(self, endpoint: str) -> None:
        af_unix = getattr(socket, "AF_UNIX", None)
        if af_unix is None:
            raise VivariumConnectionError("このプラットフォームは AF_UNIX に未対応です。")
        sock = socket.socket(af_unix, socket.SOCK_STREAM)
        sock.connect(endpoint)
        self._sock: socket.socket = sock
        self._write_lock = threading.Lock()
        self._closed = False

    def read_some(self, max_bytes: int = 65536) -> bytes:
        """ソケットから最大 ``max_bytes`` バイトを受信する。

        Args:
            max_bytes: 1 回の受信上限バイト数。

        Returns:
            受信したバイト列。EOF・エラー時は ``b""``。
        """
        try:
            return self._sock.recv(max_bytes)
        except OSError:
            return b""

    def write_all(self, data: bytes) -> None:
        """``_write_lock`` で直列化してフレーム全量を送信する。

        Args:
            data: 送信するフレームバイト列。
        """
        with self._write_lock:
            if self._closed:
                raise VivariumConnectionError("ソケットは既に閉じられています。")
            self._sock.sendall(data)

    def close(self) -> None:
        """受信待機を解除してソケットを閉じる。"""
        if self._closed:
            return
        self._closed = True
        with contextlib.suppress(OSError):
            self._sock.shutdown(socket.SHUT_RDWR)
        self._sock.close()


class _TransportProtocol(Protocol):
    """LSP フレーム送受信トランスポートの内部構造プロトコル。"""

    def read_some(self, max_bytes: int = 65536) -> bytes:
        """最大 ``max_bytes`` バイトを受信する。

        Args:
            max_bytes: 1 回の受信上限バイト数。

        Returns:
            受信したバイト列。EOF・エラー時は ``b""``。
        """
        ...

    def write_all(self, data: bytes) -> None:
        """``data`` 全量を送信する。

        Args:
            data: 送信するバイト列。
        """
        ...

    def close(self) -> None:
        """トランスポートを閉じる。"""
        ...


def _open_transport(endpoint: str) -> _TransportProtocol:
    """プラットフォームに応じた IPC トランスポートを開く。

    Args:
        endpoint: Named Pipe パスまたは Unix ソケットパス。

    Returns:
        接続済みトランスポートインスタンス。
    """
    return (
        _WinOverlappedPipe(endpoint) if sys.platform == "win32" else _UnixSocketTransport(endpoint)
    )


def _read_lsp_frame(
    transport: _TransportProtocol,
    buf: bytearray,
    max_frame_bytes: int = DEFAULT_MAX_FRAME_BYTES,
) -> bytes | None:
    """``Content-Length`` ヘッダー付きフレーム本文を 1 件読み込む。

    Args:
        transport: 読み取り元トランスポート。
        buf: 未処理バイトを保持する受信バッファ。
        max_frame_bytes: 許可する最大ペイロード長（バイト）。

    Returns:
        フレーム本文バイト列。正常 EOF の場合は ``None``。
    """
    while True:
        sep = buf.find(b"\r\n\r\n")
        if sep != -1:
            if sep > MAX_HEADER_BYTES:
                raise VivariumConnectionError("LSP ヘッダーが上限を超えました。")
            header_text = bytes(buf[:sep]).decode("ascii")
            del buf[: sep + 4]
            length: int | None = None
            for line in header_text.split("\r\n"):
                if ":" in line:
                    k, v = line.split(":", 1)
                    if k.strip().lower() == "content-length":
                        if length is not None:
                            raise VivariumConnectionError(
                                "重複する Content-Length ヘッダーが含まれています。"
                            )
                        try:
                            length = int(v.strip())
                        except ValueError as exc:
                            raise VivariumConnectionError(
                                "不正な Content-Length ヘッダーです。"
                            ) from exc
            if length is None or length < 0 or length > max_frame_bytes:
                raise VivariumConnectionError("不正な Content-Length ヘッダーです。")
            while len(buf) < length:
                chunk = transport.read_some(min(max(65536, length - len(buf)), 1024 * 1024))
                if not chunk:
                    raise VivariumConnectionError("フレーム本文受信中に切断されました。")
                buf.extend(chunk)
            body = bytes(buf[:length])
            del buf[:length]
            return body
        if len(buf) > MAX_HEADER_BYTES:
            raise VivariumConnectionError("LSP ヘッダーが上限を超えました。")
        chunk = transport.read_some(65536)
        if not chunk:
            if buf:
                raise VivariumConnectionError("フレームヘッダー受信中に切断されました。")
            return None
        buf.extend(chunk)


class _PendingCall:
    """実行中 RPC 呼び出しの完了 Future とコールバックを保持する。"""

    def __init__(
        self,
        fut: concurrent.futures.Future[Any],
        on_progress: ProgressCallback | None,
        error_decoder: Callable[[str, Any], Exception] | None,
        caller_ctx: contextvars.Context | None = None,
    ) -> None:
        self.fut = fut
        self.on_progress = on_progress
        self.error_decoder = error_decoder
        self.caller_ctx = caller_ctx
        self.progress_seqs: set[int] = set()


class _TxScope:
    """単一タスク／スレッドに紐づくトランザクションスコープ状態。"""

    def __init__(self, label: str, *, interactive: bool) -> None:
        self.label = label
        self.interactive = interactive
        self.tx_id: int | None = None
        self.starting = False
        self.ended = False
        self.batch_commands: list[dict[str, Any]] = []
        # バッチ送信前に with alloc_blob/alloc_tensor を抜けても早期解放しないよう遅延保持する。
        self.deferred_shm_releases: list[str] = []


class RpcConnection:
    """同期 / asyncio クライアント共通の多重化 JSON-RPC 2.0 接続。"""

    def __init__(
        self,
        endpoint: str,
        token: str,
        package_name: str,
        *,
        max_frame_bytes: int = DEFAULT_MAX_FRAME_BYTES,
        max_buffered_events: int = DEFAULT_MAX_BUFFERED_EVENTS,
        event_decoders: dict[str, Callable[[Any], Any]] | None = None,
        _transport: _TransportProtocol | None = None,
    ) -> None:
        self.endpoint = endpoint
        self.package_name = package_name
        self._max_frame_bytes = max_frame_bytes
        # 単体テストからインメモリ/socketpair トランスポートを注入できるようにする。
        self._transport: _TransportProtocol = (
            _transport if _transport is not None else _open_transport(endpoint)
        )
        self._lock = threading.Lock()
        self._tx_cond = threading.Condition()
        self._async_tx_waiters: list[concurrent.futures.Future[None]] = []
        self._next_id = 1
        self._pending: dict[int, _PendingCall] = {}
        self._event_listeners: list[EventCallback] = []
        self._event_decoders: dict[str, Callable[[Any], Any]] = (
            dict(event_decoders) if event_decoders is not None else {}
        )
        self._event_cond = threading.Condition()
        self._async_event_waiters: list[concurrent.futures.Future[None]] = []
        self._event_queue: queue.Queue[tuple[str, Any]] = queue.Queue(maxsize=max_buffered_events)
        # ユーザーコールバック内からの同期 RPC が _reader_thread を詰まらせないよう
        # 専用スレッドへ逃がす。
        self._cb_cond = threading.Condition()
        self._cb_next_seq = 0
        self._cb_active_seqs: set[int] = set()
        self._cb_waiters: list[tuple[set[int], concurrent.futures.Future[None]]] = []
        self._cb_closed = False
        self._callback_queue: queue.Queue[tuple[int, Callable[[], Any]] | None] = queue.Queue(
            maxsize=max(max_buffered_events, 256)
        )
        self._callback_sentinel_sent = False
        self._shm_sentinel_sent = False
        self._closed = False
        # GC ファイナライザからロック非取得で解放を依頼するため SimpleQueue を使用する。
        self._deferred_shm_queue: queue.SimpleQueue[str | None] = queue.SimpleQueue()
        # タスク／スレッドごとにバッチ状態を分離し、AsyncClient 並行実行での混入を防ぐ。
        self._tx_var: contextvars.ContextVar[_TxScope | None] = contextvars.ContextVar(
            f"vivarium_tx_{id(self)}", default=None
        )
        self._active_interactive_scope: _TxScope | None = None
        self._manual_tx_tokens: dict[int, contextvars.Token[_TxScope | None]] = {}
        self._deferred_shm_thread = threading.Thread(target=self._deferred_shm_loop, daemon=True)
        self._deferred_shm_thread.start()
        self._callback_thread = threading.Thread(target=self._callback_loop, daemon=True)
        self._callback_thread.start()
        self._reader_thread = threading.Thread(target=self._read_loop, daemon=True)
        self._reader_thread.start()
        try:
            self.call_raw(
                "rpc.handshake",
                {
                    "protocolVersion": PROTOCOL_VERSION,
                    "token": token,
                    "clientName": f"vivarium-cpp-python/{package_name}",
                    "clientPid": os.getpid(),
                },
            )
        except BaseException:
            self.close()
            raise

    def _send_json(self, obj: dict[str, Any]) -> None:
        """JSON-RPC オブジェクトを LSP フレーム化して送信する。

        Args:
            obj: 送信するリクエストまたは通知辞書。
        """
        # NaN / Infinity は不正 JSON として拒否されるため送信前に即時エラー化する。
        body = json.dumps(obj, ensure_ascii=False, allow_nan=False, separators=(",", ":")).encode(
            "utf-8"
        )
        frame = f"Content-Length: {len(body)}\r\n\r\n".encode("ascii") + body
        self._transport.write_all(frame)

    def _notify_tx_waiters_locked(self) -> list[concurrent.futures.Future[None]]:
        """``_tx_cond`` 保持下で同期・非同期のトランザクション待機者を起床させる。

        Returns:
            ロック外で ``set_result(None)`` を呼ぶべき Future 一覧。
        """
        self._tx_cond.notify_all()
        waiters = self._async_tx_waiters
        self._async_tx_waiters = []
        return waiters

    def _resolve_unit_futures(self, waiters: list[concurrent.futures.Future[None]]) -> None:
        """取り出した待機 Future 群をロック外で完了させる。

        Args:
            waiters: 解決対象の Future 一覧。
        """
        for waiter in waiters:
            if not waiter.done():
                with contextlib.suppress(concurrent.futures.InvalidStateError):
                    waiter.set_result(None)

    def _notify_cb_waiters_locked(self) -> list[concurrent.futures.Future[None]]:
        """``_cb_cond`` 保持下で完了条件を満たしたコールバック待機者を抽出する。

        Returns:
            ロック外で ``set_result(None)`` を呼ぶべき Future 一覧。
        """
        self._cb_cond.notify_all()
        if not self._cb_waiters:
            return []
        ready: list[concurrent.futures.Future[None]] = []
        remaining: list[tuple[set[int], concurrent.futures.Future[None]]] = []
        for target_seqs, waiter in self._cb_waiters:
            if self._cb_closed or not (target_seqs & self._cb_active_seqs):
                ready.append(waiter)
            else:
                remaining.append((target_seqs, waiter))
        self._cb_waiters = remaining
        return ready

    def _notify_event_waiters_locked(self) -> list[concurrent.futures.Future[None]]:
        """``_event_cond`` 保持下で非同期イベント待機者を抽出する。

        Returns:
            ロック外で ``set_result(None)`` を呼ぶべき Future 一覧。
        """
        self._event_cond.notify_all()
        waiters = self._async_event_waiters
        self._async_event_waiters = []
        return waiters

    def _enqueue_callback(
        self,
        fn: Callable[[], Any] | None,
        *,
        pending: _PendingCall | None = None,
    ) -> int:
        """専用コールバックワーカへ処理を投入する（満杯時は最古項目を破棄）。

        Args:
            fn: 実行するコールバック。終了センチネルは ``None``。
            pending: 進捗通知の紐づけ先呼び出し状態。指定時はシーケンス番号を登録する。

        Returns:
            割り当てたシーケンス番号（センチネル時は ``0``）。
        """
        cb_cond = self._cb_cond
        if fn is None:
            while True:
                try:
                    self._callback_queue.put_nowait(None)
                    return 0
                except queue.Full:
                    with contextlib.suppress(queue.Empty):
                        evicted = self._callback_queue.get_nowait()
                        if evicted is not None:
                            with cb_cond:
                                self._cb_active_seqs.discard(evicted[0])
                                ready = self._notify_cb_waiters_locked()
                            self._resolve_unit_futures(ready)
        with cb_cond:
            self._cb_next_seq += 1
            seq = self._cb_next_seq
            self._cb_active_seqs.add(seq)
            if pending is not None:
                pending.progress_seqs.add(seq)
        item = (seq, fn)
        while True:
            try:
                self._callback_queue.put_nowait(item)
                return seq
            except queue.Full:
                with contextlib.suppress(queue.Empty):
                    evicted = self._callback_queue.get_nowait()
                    if evicted is not None:
                        with cb_cond:
                            self._cb_active_seqs.discard(evicted[0])
                            ready = self._notify_cb_waiters_locked()
                        self._resolve_unit_futures(ready)

    def _drain_pending_callbacks(self, pending: _PendingCall) -> None:
        """対象 RPC に紐づく進捗コールバックのみの完了を待機する。

        Args:
            pending: 完了待機対象のリクエスト状態。
        """
        if threading.current_thread() is self._callback_thread:
            return
        with self._cb_cond:
            target_seqs = set(pending.progress_seqs)
            while not self._cb_closed and (target_seqs & self._cb_active_seqs):
                self._cb_cond.wait()

    async def _drain_pending_callbacks_async(self, pending: _PendingCall) -> None:
        """スレッドプールを占有せず対象 RPC の進捗コールバック完了を待機する。

        Args:
            pending: 完了待機対象のリクエスト状態。
        """
        if threading.current_thread() is self._callback_thread:
            return
        with self._cb_cond:
            target_seqs = set(pending.progress_seqs)
            if self._cb_closed or not (target_seqs & self._cb_active_seqs):
                return
            waiter: concurrent.futures.Future[None] = concurrent.futures.Future()
            self._cb_waiters.append((target_seqs, waiter))
        try:
            await asyncio.wrap_future(waiter)
        finally:
            with self._cb_cond:
                self._cb_waiters = [entry for entry in self._cb_waiters if entry[1] is not waiter]

    def _callback_loop(self) -> None:
        """受信スレッド外で進捗／イベントコールバックを直列実行する。"""
        while True:
            item = self._callback_queue.get()
            if item is None:
                with self._cb_cond:
                    self._cb_closed = True
                    ready = self._notify_cb_waiters_locked()
                self._resolve_unit_futures(ready)
                return
            seq, task = item
            try:
                ret = task()
                if inspect.iscoroutine(ret):
                    ret.close()
                    _logger.warning(
                        "async def コールバックはサポートされていません。"
                        "同期関数を登録してください。"
                    )
            except Exception:
                _logger.debug("コールバック実行中に例外が発生しました。", exc_info=True)
            finally:
                with self._cb_cond:
                    self._cb_active_seqs.discard(seq)
                    ready = self._notify_cb_waiters_locked()
                self._resolve_unit_futures(ready)

    def _deferred_shm_loop(self) -> None:
        """GC ファイナライザから投入された共有メモリリース ID を専用スレッドで解放する。"""
        while True:
            lease_id = self._deferred_shm_queue.get()
            if lease_id is None:
                return
            if not self._closed:
                try:
                    self.release_shm(lease_id)
                except (OSError, VivariumConnectionError, VivariumSharedMemoryError, RuntimeError):
                    _logger.debug(
                        "遅延共有メモリリース解放に失敗しました (lease_id=%s)。",
                        lease_id,
                        exc_info=True,
                    )

    def _read_loop(self) -> None:
        """受信フレームを応答・進捗・イベントへ振り分けるデーモンループ。"""
        buf = bytearray()
        try:
            while not self._closed:
                raw = _read_lsp_frame(self._transport, buf, max_frame_bytes=self._max_frame_bytes)
                if raw is None:
                    break
                msg = json.loads(raw.decode("utf-8"))
                method = msg.get("method")
                if method == "$/progress":
                    params = msg.get("params") or {}
                    req_id = params.get("id")
                    with self._lock:
                        pending = self._pending.get(req_id) if isinstance(req_id, int) else None
                    if pending is not None and pending.on_progress is not None:
                        cb = pending.on_progress
                        caller_ctx = pending.caller_ctx
                        prog = float(params.get("progress", 0.0))
                        msg_text = str(params.get("message", ""))
                        if caller_ctx is not None:
                            self._enqueue_callback(
                                lambda cb=cb, ctx=caller_ctx, p=prog, m=msg_text: ctx.run(cb, p, m),
                                pending=pending,
                            )
                        else:
                            self._enqueue_callback(
                                lambda cb=cb, p=prog, m=msg_text: cb(p, m),
                                pending=pending,
                            )
                    continue
                if method == "rpc.event":
                    params = msg.get("params") or {}
                    topic = str(params.get("topic", ""))
                    raw_payload = params.get("payload")
                    decoder = self._event_decoders.get(topic)
                    if decoder is not None and raw_payload is not None:
                        try:
                            payload = decoder(raw_payload)
                        except Exception:
                            _logger.debug(
                                "イベントペイロードのデコードに失敗しました (topic=%s)。",
                                topic,
                                exc_info=True,
                            )
                            payload = raw_payload
                    else:
                        payload = raw_payload
                    item = (topic, payload)
                    while True:
                        try:
                            self._event_queue.put_nowait(item)
                            break
                        except queue.Full:
                            with contextlib.suppress(queue.Empty):
                                self._event_queue.get_nowait()
                    with self._event_cond:
                        ev_waiters = self._notify_event_waiters_locked()
                    self._resolve_unit_futures(ev_waiters)
                    with self._lock:
                        listeners = list(self._event_listeners)
                    for cb in listeners:
                        self._enqueue_callback(lambda cb=cb, t=topic, p=payload: cb(t, p))
                    continue
                msg_id = msg.get("id")
                if isinstance(msg_id, int) and not isinstance(msg_id, bool):
                    with self._lock:
                        pending = self._pending.pop(msg_id, None)
                    if pending is None or pending.fut.done():
                        continue
                    if "error" in msg and msg["error"] is not None:
                        err = msg["error"]
                        code = int(err.get("code", -32603))
                        em = str(err.get("message", "RPC error"))
                        data = err.get("data")
                        if (
                            code == -32002
                            and pending.error_decoder is not None
                            and data is not None
                        ):
                            try:
                                decoded_exc = pending.error_decoder(em, data)
                            except Exception:
                                _logger.debug(
                                    "ドメインエラーのデコードに失敗しました (code=%s)。",
                                    code,
                                    exc_info=True,
                                )
                                decoded_exc = raise_for_rpc_error(code, em, data)
                            pending.fut.set_exception(decoded_exc)
                        else:
                            pending.fut.set_exception(raise_for_rpc_error(code, em, data))
                    else:
                        pending.fut.set_result(msg.get("result"))
        except Exception as exc:
            self._fail_all(VivariumConnectionError(str(exc)))
        finally:
            self._fail_all(VivariumConnectionError("接続が閉じられました。"))

    def _fail_all(self, exc: Exception) -> None:
        """接続を閉鎖状態にし、待機中の全 Future を例外で解決する。

        Args:
            exc: 待機中呼び出し元へ伝播する例外。
        """
        with self._lock:
            self._closed = True
            sent = self._callback_sentinel_sent
            self._callback_sentinel_sent = True
            shm_sent = self._shm_sentinel_sent
            self._shm_sentinel_sent = True
            items = list(self._pending.values())
            self._pending.clear()
        with self._tx_cond:
            tx_waiters = self._notify_tx_waiters_locked()
        self._resolve_unit_futures(tx_waiters)
        with self._event_cond:
            ev_waiters = self._notify_event_waiters_locked()
        self._resolve_unit_futures(ev_waiters)
        if not shm_sent:
            self._deferred_shm_queue.put(None)
        if not sent:
            self._enqueue_callback(None)
        for pending in items:
            if not pending.fut.done():
                pending.fut.set_exception(exc)

    def _submit_pending(
        self,
        method: str,
        params: dict[str, Any],
        *,
        on_progress: ProgressCallback | None = None,
        error_decoder: Callable[[str, Any], Exception] | None = None,
        tx_id: int | None = None,
    ) -> tuple[int, _PendingCall]:
        """JSON-RPC リクエストを送信し、ID と内部 ``_PendingCall`` を返す。

        Args:
            method: ワイヤ RPC メソッド名。
            params: パラメータ辞書。
            on_progress: 進捗通知コールバック。
            error_decoder: 型付きドメインエラー復元関数。
            tx_id: 対話型トランザクション実行時の関連トランザクション ID。

        Returns:
            ``(request_id, pending_call)`` のタプル。
        """
        fut: concurrent.futures.Future[Any] = concurrent.futures.Future()
        # _read_loop へ公開する前に RUNNING へ遷移させ、高速応答との set_running 競合を防ぐ。
        fut.set_running_or_notify_cancel()
        caller_ctx = contextvars.copy_context() if on_progress is not None else None
        pending = _PendingCall(fut, on_progress, error_decoder, caller_ctx)
        with self._lock:
            if self._closed:
                raise VivariumConnectionError("接続は既に閉じられています。")
            req_id = self._next_id
            self._next_id += 1
            self._pending[req_id] = pending
        payload: dict[str, Any] = {
            "jsonrpc": "2.0",
            "id": req_id,
            "method": method,
            "params": params,
        }
        if tx_id is not None:
            payload["txId"] = tx_id
        try:
            self._send_json(payload)
        except BaseException:
            with self._lock:
                self._pending.pop(req_id, None)
            raise
        return req_id, pending

    def submit_raw(
        self,
        method: str,
        params: dict[str, Any],
        *,
        on_progress: ProgressCallback | None = None,
        error_decoder: Callable[[str, Any], Exception] | None = None,
        tx_id: int | None = None,
    ) -> tuple[int, concurrent.futures.Future[Any]]:
        """JSON-RPC リクエストを送信し、ID と完了 Future を返す。

        Args:
            method: ワイヤ RPC メソッド名。
            params: パラメータ辞書。
            on_progress: 進捗通知コールバック。
            error_decoder: 型付きドメインエラー復元関数。
            tx_id: 対話型トランザクション実行時の関連トランザクション ID。

        Returns:
            ``(request_id, result_future)`` のタプル。
        """
        req_id, pending = self._submit_pending(
            method,
            params,
            on_progress=on_progress,
            error_decoder=error_decoder,
            tx_id=tx_id,
        )
        return req_id, pending.fut

    def send_cancel(self, req_id: int) -> None:
        """実行中リクエストに対する協調キャンセル通知を送信する。

        Args:
            req_id: キャンセル対象リクエスト ID。
        """
        if not self._closed:
            with contextlib.suppress(OSError, VivariumConnectionError):
                self._send_json(
                    {"jsonrpc": "2.0", "method": "$/cancelRequest", "params": {"id": req_id}}
                )

    def call_raw(
        self,
        method: str,
        params: dict[str, Any],
        *,
        timeout: float | None = None,
        on_progress: ProgressCallback | None = None,
        error_decoder: Callable[[str, Any], Exception] | None = None,
        tx_id: int | None = None,
    ) -> Any:
        """JSON-RPC メソッドを同期実行し、タイムアウト時はキャンセル通知を送る。

        Args:
            method: ワイヤ RPC メソッド名。
            params: パラメータ辞書。
            timeout: 秒単位のタイムアウト。
            on_progress: 進捗通知コールバック。
            error_decoder: 型付きドメインエラー復元関数。
            tx_id: 対話型トランザクション実行時の関連トランザクション ID。

        Returns:
            ホストから返却された ``result`` 値。
        """
        req_id, pending = self._submit_pending(
            method,
            params,
            on_progress=on_progress,
            error_decoder=error_decoder,
            tx_id=tx_id,
        )
        try:
            res = pending.fut.result(timeout=timeout)
        except BaseException:
            if not pending.fut.done():
                self.send_cancel(req_id)
            raise
        if on_progress is not None:
            self._drain_pending_callbacks(pending)
        return res

    async def call_raw_async(
        self,
        method: str,
        params: dict[str, Any],
        *,
        timeout: float | None = None,
        on_progress: ProgressCallback | None = None,
        error_decoder: Callable[[str, Any], Exception] | None = None,
        tx_id: int | None = None,
    ) -> Any:
        """スレッドプールを占有せずに JSON-RPC メソッドを非同期実行する。

        Args:
            method: ワイヤ RPC メソッド名。
            params: パラメータ辞書。
            timeout: 秒単位のタイムアウト。
            on_progress: 進捗通知コールバック。
            error_decoder: 型付きドメインエラー復元関数。
            tx_id: 対話型トランザクション実行時の関連トランザクション ID。

        Returns:
            ホストから返却された ``result`` 値。
        """
        req_id, pending = self._submit_pending(
            method,
            params,
            on_progress=on_progress,
            error_decoder=error_decoder,
            tx_id=tx_id,
        )
        afut = asyncio.wrap_future(pending.fut)
        try:
            if timeout is not None:
                res = await asyncio.wait_for(afut, timeout=timeout)
            else:
                res = await afut
        except BaseException:
            # wait_for や task.cancel()（BaseException 派生）で即時キャンセルを送信する。
            if not pending.fut.done() or afut.cancelled():
                self.send_cancel(req_id)
            raise
        if on_progress is not None:
            await self._drain_pending_callbacks_async(pending)
        return res

    async def _wait_tx_cond_async(self, predicate: Callable[[], bool]) -> None:
        """スレッドを占有せず ``predicate`` が真になるまでトランザクション状態を待機する。

        Args:
            predicate: ``_tx_cond`` 保持下で評価する継続解除条件。
        """
        while True:
            with self._tx_cond:
                if self._closed:
                    raise VivariumConnectionError("接続は既に閉じられています。")
                if predicate():
                    return
                waiter: concurrent.futures.Future[None] = concurrent.futures.Future()
                self._async_tx_waiters.append(waiter)
            try:
                await asyncio.wrap_future(waiter)
            finally:
                with self._tx_cond:
                    if waiter in self._async_tx_waiters:
                        self._async_tx_waiters.remove(waiter)

    def _current_tx_scope(self) -> _TxScope | None:
        """現在のタスク／スレッドで有効なトランザクションスコープを返す。

        Returns:
            アクティブな ``_TxScope``。スコープ外または終了済みは ``None``。
        """
        scope = self._tx_var.get()
        if scope is None or scope.ended:
            return None
        return scope

    @property
    def in_batch_transaction(self) -> bool:
        """非対話型バッチトランザクションを記録中かどうかを返す。

        Returns:
            バッチコマンドを記録中の場合 ``True``。
        """
        scope = self._current_tx_scope()
        return scope is not None and not scope.interactive

    def _attach_tx_scope(self, scope: _TxScope) -> contextvars.Token[_TxScope | None]:
        """現在のタスク／スレッドへトランザクションスコープを束縛する。

        Args:
            scope: 束縛する新規スコープ。

        Returns:
            終了時に ``_detach_tx_scope`` へ渡す ``ContextVar`` トークン。
        """
        if self._current_tx_scope() is not None:
            raise VivariumTransactionError(-32004, "トランザクションのネストは許可されていません。")
        return self._tx_var.set(scope)

    def _detach_tx_scope(self, token: contextvars.Token[_TxScope | None]) -> None:
        """束縛していたトランザクションスコープを解除する。

        Args:
            token: ``_attach_tx_scope`` が返したトークン。
        """
        self._tx_var.reset(token)

    def _release_aborted_tx_scope(self, scope: _TxScope) -> None:
        """開始中断された対話型トランザクションスコープを解放して待機者を起床させる。

        Args:
            scope: 解放対象のトランザクションスコープ。
        """
        with self._tx_cond:
            scope.starting = False
            scope.ended = True
            if self._active_interactive_scope is scope:
                self._active_interactive_scope = None
            tx_waiters = self._notify_tx_waiters_locked()
        self._resolve_unit_futures(tx_waiters)

    def _handle_aborted_tx_begin(
        self,
        scope: _TxScope,
        req_id: int,
        fut: concurrent.futures.Future[Any],
    ) -> None:
        """``rpc.tx.begin`` 中断時の協調キャンセルと入れ違い開始時の自動ロールバックを行う。

        Args:
            scope: 中断された対話型トランザクションスコープ。
            req_id: ``rpc.tx.begin`` のリクエスト ID。
            fut: ``rpc.tx.begin`` の応答 Future。
        """
        self.send_cancel(req_id)

        def _on_begin_done(done_fut: concurrent.futures.Future[Any]) -> None:
            """``rpc.tx.begin`` 応答確定後に必要に応じてロールバック完了を待ってロックを解放する。

            Args:
                done_fut: 完了した ``rpc.tx.begin`` の Future。
            """
            tx_id: int | None = None
            with contextlib.suppress(BaseException):
                res = done_fut.result()
                if isinstance(res, dict) and "txId" in res:
                    tx_id = int(res["txId"])
            if tx_id is not None and not self._closed:
                try:
                    _, rb_fut = self.submit_raw("rpc.tx.rollback", {}, tx_id=tx_id)
                except BaseException:
                    self._release_aborted_tx_scope(scope)
                    return
                rb_fut.add_done_callback(lambda _f: self._release_aborted_tx_scope(scope))
                return
            self._release_aborted_tx_scope(scope)

        fut.add_done_callback(_on_begin_done)

    def _start_tx_scope(self, scope: _TxScope) -> None:
        """対話型トランザクションの場合にホストへ ``rpc.tx.begin`` を送信し ``txId`` を保存する。

        Args:
            scope: 開始対象のトランザクションスコープ。
        """
        if not scope.interactive:
            return
        with self._tx_cond:
            while self._active_interactive_scope is not None:
                if threading.current_thread() is self._callback_thread:
                    raise VivariumTransactionError(
                        -32004,
                        "対話型トランザクション実行中にイベントコールバック内から"
                        "別の対話型トランザクションを開始することはできません。",
                    )
                self._tx_cond.wait()
            scope.starting = True
            self._active_interactive_scope = scope
        try:
            req_id, fut = self.submit_raw("rpc.tx.begin", {"label": scope.label})
        except BaseException:
            self._release_aborted_tx_scope(scope)
            raise
        try:
            raw = fut.result()
            if isinstance(raw, dict) and "txId" in raw:
                scope.tx_id = int(raw["txId"])
        except BaseException:
            self._handle_aborted_tx_begin(scope, req_id, fut)
            raise
        with self._tx_cond:
            scope.starting = False
            tx_waiters = self._notify_tx_waiters_locked()
        self._resolve_unit_futures(tx_waiters)

    async def _start_tx_scope_async(self, scope: _TxScope) -> None:
        """スレッドを占有せず対話型トランザクションを開始して ``txId`` を保存する。

        Args:
            scope: 開始対象のトランザクションスコープ。
        """
        if not scope.interactive:
            return
        while True:
            await self._wait_tx_cond_async(lambda: self._active_interactive_scope is None)
            with self._tx_cond:
                if self._closed:
                    raise VivariumConnectionError("接続は既に閉じられています。")
                if self._active_interactive_scope is None:
                    scope.starting = True
                    self._active_interactive_scope = scope
                    break
        try:
            req_id, fut = self.submit_raw("rpc.tx.begin", {"label": scope.label})
        except BaseException:
            self._release_aborted_tx_scope(scope)
            raise
        try:
            raw = await asyncio.wrap_future(fut)
            if isinstance(raw, dict) and "txId" in raw:
                scope.tx_id = int(raw["txId"])
        except BaseException:
            self._handle_aborted_tx_begin(scope, req_id, fut)
            raise
        with self._tx_cond:
            scope.starting = False
            tx_waiters = self._notify_tx_waiters_locked()
        self._resolve_unit_futures(tx_waiters)

    def _finish_tx_scope(self, scope: _TxScope, *, commit: bool) -> Any:
        """スコープを終了し、対話型 commit/rollback またはバッチ一括送信を行う。

        Args:
            scope: 終了対象のトランザクションスコープ。
            commit: コミットする場合 ``True``、ロールバックする場合 ``False``。

        Returns:
            ホスト応答辞書または ``None``。
        """
        with self._tx_cond:
            while scope.starting:
                self._tx_cond.wait()
            if scope.ended:
                return None
            scope.ended = True
            tx_id = scope.tx_id
            cmds = list(scope.batch_commands)
            scope.batch_commands.clear()
            deferred_leases = list(scope.deferred_shm_releases)
            scope.deferred_shm_releases.clear()
        if scope.interactive:
            try:
                return self.call_raw(
                    "rpc.tx.commit" if commit else "rpc.tx.rollback",
                    {},
                    tx_id=tx_id,
                )
            finally:
                with self._tx_cond:
                    if self._active_interactive_scope is scope:
                        self._active_interactive_scope = None
                    tx_waiters = self._notify_tx_waiters_locked()
                self._resolve_unit_futures(tx_waiters)
        try:
            if commit and cmds:
                return self.call_raw(
                    "rpc.batch_transaction",
                    {"label": scope.label, "commands": cmds},
                )
            return None
        finally:
            # バッチ送信の完了・失敗を待ってから遅延登録されたリースを一括解放する。
            for lid in deferred_leases:
                self._auto_release_shm(lid)

    async def _finish_tx_scope_async(self, scope: _TxScope, *, commit: bool) -> Any:
        """スレッドを占有せずスコープを終了し、commit/rollback またはバッチ送信を行う。

        Args:
            scope: 終了対象のトランザクションスコープ。
            commit: コミットする場合 ``True``、ロールバックする場合 ``False``。

        Returns:
            ホスト応答辞書または ``None``。
        """
        while True:
            await self._wait_tx_cond_async(lambda: not scope.starting)
            with self._tx_cond:
                if scope.starting:
                    continue
                if scope.ended:
                    return None
                scope.ended = True
                tx_id = scope.tx_id
                cmds = list(scope.batch_commands)
                scope.batch_commands.clear()
                deferred_leases = list(scope.deferred_shm_releases)
                scope.deferred_shm_releases.clear()
                break
        if scope.interactive:
            try:
                return await self.call_raw_async(
                    "rpc.tx.commit" if commit else "rpc.tx.rollback",
                    {},
                    tx_id=tx_id,
                )
            finally:
                with self._tx_cond:
                    if self._active_interactive_scope is scope:
                        self._active_interactive_scope = None
                    tx_waiters = self._notify_tx_waiters_locked()
                self._resolve_unit_futures(tx_waiters)
        try:
            if commit and cmds:
                return await self.call_raw_async(
                    "rpc.batch_transaction",
                    {"label": scope.label, "commands": cmds},
                )
            return None
        finally:
            # バッチ完了後に順次解放し、キャンセル割り込み時は残りを遅延キューへ逃がす。
            for idx, lid in enumerate(deferred_leases):
                if self._closed:
                    break
                try:
                    await self.call_raw_async("rpc.shm.release", {"leaseId": lid})
                except asyncio.CancelledError:
                    if not self._closed:
                        for remaining in deferred_leases[idx:]:
                            self._deferred_shm_queue.put(remaining)
                    raise
                except BaseException:
                    _logger.debug("バッチ終了後の共有メモリリース解放に失敗: %s", lid)

    def _wait_if_other_interactive_tx(self) -> None:
        """他タスク／他スレッドの対話型トランザクション完了を待機する。"""
        with self._tx_cond:
            while self._active_interactive_scope is not None:
                if threading.current_thread() is self._callback_thread:
                    raise VivariumTransactionError(
                        -32004,
                        "対話型トランザクション実行中にイベントコールバック内から"
                        "トランザクション外の同期 RPC を呼び出すことはできません。",
                    )
                self._tx_cond.wait()

    def invoke_command(
        self,
        method: str,
        params: dict[str, Any],
        *,
        timeout: float | None = None,
        on_progress: ProgressCallback | None = None,
        error_decoder: Callable[[str, Any], Exception] | None = None,
    ) -> Any:
        """コマンドを即時実行するか、バッチトランザクション中はバッファに積む。

        Args:
            method: ワイヤコマンド名。
            params: パラメータ辞書。
            timeout: 秒単位のタイムアウト。
            on_progress: 進捗通知コールバック。
            error_decoder: 型付きドメインエラー復元関数。

        Returns:
            即時実行時は戻り値、バッチ記録中は ``None``。
        """
        scope = self._current_tx_scope()
        if scope is not None:
            if not scope.interactive:
                scope.batch_commands.append({"method": method, "params": params})
                return None
            with self._tx_cond:
                while scope.starting:
                    self._tx_cond.wait()
                tx_id = scope.tx_id
            if tx_id is None:
                raise VivariumTransactionError(
                    -32004, "対話型トランザクションは既に終了しています。"
                )
            return self.call_raw(
                method,
                params,
                timeout=timeout,
                on_progress=on_progress,
                error_decoder=error_decoder,
                tx_id=tx_id,
            )

        self._wait_if_other_interactive_tx()
        return self.call_raw(
            method,
            params,
            timeout=timeout,
            on_progress=on_progress,
            error_decoder=error_decoder,
        )

    def invoke_query(
        self,
        method: str,
        params: dict[str, Any],
        *,
        timeout: float | None = None,
        on_progress: ProgressCallback | None = None,
        error_decoder: Callable[[str, Any], Exception] | None = None,
    ) -> Any:
        """読み取り専用クエリを実行する（バッチトランザクション中は拒否）。

        Args:
            method: ワイヤクエリ名。
            params: パラメータ辞書。
            timeout: 秒単位のタイムアウト。
            on_progress: 進捗通知コールバック。
            error_decoder: 型付きドメインエラー復元関数。

        Returns:
            ホストから返却された ``result`` 値。
        """
        scope = self._current_tx_scope()
        if scope is not None:
            if not scope.interactive:
                raise VivariumTransactionError(
                    -32004,
                    "バッチトランザクション内ではクエリを実行できません。"
                    "interactive=True を使用してください。",
                )
            with self._tx_cond:
                while scope.starting:
                    self._tx_cond.wait()
                tx_id = scope.tx_id
            if tx_id is None:
                raise VivariumTransactionError(
                    -32004, "対話型トランザクションは既に終了しています。"
                )
            return self.call_raw(
                method,
                params,
                timeout=timeout,
                on_progress=on_progress,
                error_decoder=error_decoder,
                tx_id=tx_id,
            )

        self._wait_if_other_interactive_tx()
        return self.call_raw(
            method,
            params,
            timeout=timeout,
            on_progress=on_progress,
            error_decoder=error_decoder,
        )

    async def invoke_command_async(
        self,
        method: str,
        params: dict[str, Any],
        *,
        timeout: float | None = None,
        on_progress: ProgressCallback | None = None,
        error_decoder: Callable[[str, Any], Exception] | None = None,
    ) -> Any:
        """スレッドを占有せずコマンドを非同期実行するか、バッチ中に記録する。

        Args:
            method: ワイヤコマンド名。
            params: パラメータ辞書。
            timeout: 秒単位のタイムアウト。
            on_progress: 進捗通知コールバック。
            error_decoder: 型付きドメインエラー復元関数。

        Returns:
            即時実行時は戻り値、バッチ記録中は ``None``。
        """
        scope = self._current_tx_scope()
        if scope is not None:
            if not scope.interactive:
                scope.batch_commands.append({"method": method, "params": params})
                return None
            await self._wait_tx_cond_async(lambda: not scope.starting)
            with self._tx_cond:
                tx_id = scope.tx_id
            if tx_id is None:
                raise VivariumTransactionError(
                    -32004, "対話型トランザクションは既に終了しています。"
                )
            return await self.call_raw_async(
                method,
                params,
                timeout=timeout,
                on_progress=on_progress,
                error_decoder=error_decoder,
                tx_id=tx_id,
            )

        await self._wait_tx_cond_async(lambda: self._active_interactive_scope is None)
        return await self.call_raw_async(
            method,
            params,
            timeout=timeout,
            on_progress=on_progress,
            error_decoder=error_decoder,
        )

    async def invoke_query_async(
        self,
        method: str,
        params: dict[str, Any],
        *,
        timeout: float | None = None,
        on_progress: ProgressCallback | None = None,
        error_decoder: Callable[[str, Any], Exception] | None = None,
    ) -> Any:
        """スレッドを占有せず読み取り専用クエリを非同期実行する。

        Args:
            method: ワイヤクエリ名。
            params: パラメータ辞書。
            timeout: 秒単位のタイムアウト。
            on_progress: 進捗通知コールバック。
            error_decoder: 型付きドメインエラー復元関数。

        Returns:
            ホストから返却された ``result`` 値。
        """
        scope = self._current_tx_scope()
        if scope is not None:
            if not scope.interactive:
                raise VivariumTransactionError(
                    -32004,
                    "バッチトランザクション内ではクエリを実行できません。"
                    "interactive=True を使用してください。",
                )
            await self._wait_tx_cond_async(lambda: not scope.starting)
            with self._tx_cond:
                tx_id = scope.tx_id
            if tx_id is None:
                raise VivariumTransactionError(
                    -32004, "対話型トランザクションは既に終了しています。"
                )
            return await self.call_raw_async(
                method,
                params,
                timeout=timeout,
                on_progress=on_progress,
                error_decoder=error_decoder,
                tx_id=tx_id,
            )

        await self._wait_tx_cond_async(lambda: self._active_interactive_scope is None)
        return await self.call_raw_async(
            method,
            params,
            timeout=timeout,
            on_progress=on_progress,
            error_decoder=error_decoder,
        )

    def begin_tx(self, label: str, *, interactive: bool) -> None:
        """バッチまたは対話型トランザクションを開始する。

        Args:
            label: トランザクションラベル。
            interactive: 対話型モードの場合 ``True``。
        """
        scope = _TxScope(label, interactive=interactive)
        token = self._attach_tx_scope(scope)
        try:
            self._start_tx_scope(scope)
        except BaseException:
            self._detach_tx_scope(token)
            raise
        # 直接呼び出し（begin_tx / end_tx）用にスコープとトークンを紐づけておく。
        self._manual_tx_tokens[id(scope)] = token

    def end_tx(self, *, commit: bool) -> Any:
        """現在のトランザクションをコミットまたはロールバックする。

        Args:
            commit: コミットする場合 ``True``、ロールバックする場合 ``False``。

        Returns:
            ホスト応答辞書または ``None``。
        """
        scope = self._current_tx_scope()
        if scope is None:
            return None
        token = self._manual_tx_tokens.pop(id(scope), None)
        try:
            return self._finish_tx_scope(scope, commit=commit)
        finally:
            if token is not None:
                self._detach_tx_scope(token)

    def _active_batch_scope(self) -> _TxScope | None:
        """現在有効なバッチ（非対話型）トランザクションスコープを返す。

        Returns:
            バッチスコープが存在し未終了であればそのインスタンス、それ以外は ``None``。
        """
        scope = self._current_tx_scope()
        if scope is not None and not scope.interactive and not scope.ended:
            return scope
        return None

    def _try_defer_batch_shm_release(
        self,
        lease_id: str,
        bound_scope: _TxScope | None = None,
    ) -> bool:
        """バッチトランザクション中であればリース解放をスコープ終了後へ遅延登録する。

        Args:
            lease_id: 解放対象リース ID。
            bound_scope: 確保時に紐づけられたバッチスコープ。

        Returns:
            遅延キューへ登録した場合 ``True``。
        """
        scope = bound_scope if bound_scope is not None else self._current_tx_scope()
        if scope is None or scope.interactive:
            return False
        with self._tx_cond:
            if scope.ended:
                return False
            if lease_id not in scope.deferred_shm_releases:
                scope.deferred_shm_releases.append(lease_id)
            return True

    def _make_shm_releaser(self, batch_scope: _TxScope | None = None) -> Callable[[str], bool]:
        """``self`` を循環参照で保持しない弱参照リース解放コールバックを返す。

        Args:
            batch_scope: 確保時のバッチスコープ（存在時は解放をバッチ後へ遅延する）。

        Returns:
            リース ID を受け取って解放を試みる関数。
        """
        conn_ref = weakref.ref(self)

        def _release(lease_id: str) -> bool:
            """接続生存中のみホストへリース解放要求を送る（バッチ中は遅延登録する）。

            Args:
                lease_id: 解放対象リース ID。

            Returns:
                解放または遅延登録に成功した場合 ``True``。
            """
            conn = conn_ref()
            if conn is None:
                return False
            if conn._try_defer_batch_shm_release(lease_id, batch_scope):
                return True
            return conn._auto_release_shm(lease_id)

        return _release

    def _make_deferred_shm_releaser(
        self,
        batch_scope: _TxScope | None = None,
    ) -> Callable[[str], bool]:
        """GC ファイナライザからロック非取得で呼べる遅延リース解放関数を作成する。

        Args:
            batch_scope: 確保時のバッチスコープ（存在時は解放をバッチ後へ遅延する）。

        Returns:
            ``SimpleQueue`` へ解放対象リース ID を投入する弱参照クロージャ。
        """
        conn_ref = weakref.ref(self)
        q = self._deferred_shm_queue

        def _enqueue_release(lease_id: str) -> bool:
            """接続生存中のみ遅延解放キューへリース ID を積む（バッチ中はスコープ終了後へ）。

            Args:
                lease_id: 解放対象リース ID。

            Returns:
                投入または遅延登録に成功した場合 ``True``。
            """
            conn = conn_ref()
            if conn is None or conn._closed:
                return False
            if conn._try_defer_batch_shm_release(lease_id, batch_scope):
                return True
            q.put(lease_id)
            return True

        return _enqueue_release

    def alloc_blob(self, byte_length: int, *, read_only: bool = False) -> SharedBlob:
        """セッション所有の共有メモリバイトバッファを確保する。

        Args:
            byte_length: 確保するバイト長。
            read_only: 読み取り専用フラグ。

        Returns:
            コンテキストマネージャー対応の ``SharedBlob``。
        """
        batch_scope = self._active_batch_scope()
        raw = self.call_raw(
            "rpc.shm.alloc",
            {"kind": "blob", "byteLength": int(byte_length), "readOnly": read_only},
        )
        return SharedBlob(
            BlobRef.from_wire(raw),
            release_fn=self._make_shm_releaser(batch_scope),
            deferred_release_fn=self._make_deferred_shm_releaser(batch_scope),
        )

    def alloc_tensor(
        self,
        shape: list[int] | tuple[int, ...],
        dtype: str = "f32",
        *,
        read_only: bool = False,
    ) -> SharedTensor:
        """セッション所有の DLPack 共有メモリテンソルを確保する。

        Args:
            shape: 各次元の要素数。
            dtype: 標準要素型名。
            read_only: 読み取り専用フラグ。

        Returns:
            コンテキストマネージャー対応の ``SharedTensor``。
        """
        batch_scope = self._active_batch_scope()
        raw = self.call_raw(
            "rpc.shm.alloc",
            {
                "kind": "tensor",
                "dtype": dtype,
                "shape": [int(d) for d in shape],
                "readOnly": read_only,
            },
        )
        return SharedTensor(
            TensorRef.from_wire(raw),
            release_fn=self._make_shm_releaser(batch_scope),
            deferred_release_fn=self._make_deferred_shm_releaser(batch_scope),
        )

    async def alloc_blob_async(self, byte_length: int, *, read_only: bool = False) -> SharedBlob:
        """スレッドを占有せずセッション所有の共有メモリバイトバッファを確保する。

        Args:
            byte_length: 確保するバイト長。
            read_only: 読み取り専用フラグ。

        Returns:
            コンテキストマネージャー対応の ``SharedBlob``。
        """
        batch_scope = self._active_batch_scope()
        raw = await self.call_raw_async(
            "rpc.shm.alloc",
            {"kind": "blob", "byteLength": int(byte_length), "readOnly": read_only},
        )
        return SharedBlob(
            BlobRef.from_wire(raw),
            release_fn=self._make_shm_releaser(batch_scope),
            deferred_release_fn=self._make_deferred_shm_releaser(batch_scope),
        )

    async def alloc_tensor_async(
        self,
        shape: list[int] | tuple[int, ...],
        dtype: str = "f32",
        *,
        read_only: bool = False,
    ) -> SharedTensor:
        """スレッドを占有せずセッション所有の DLPack 共有メモリテンソルを確保する。

        Args:
            shape: 各次元の要素数。
            dtype: 標準要素型名。
            read_only: 読み取り専用フラグ。

        Returns:
            コンテキストマネージャー対応の ``SharedTensor``。
        """
        batch_scope = self._active_batch_scope()
        raw = await self.call_raw_async(
            "rpc.shm.alloc",
            {
                "kind": "tensor",
                "dtype": dtype,
                "shape": [int(d) for d in shape],
                "readOnly": read_only,
            },
        )
        return SharedTensor(
            TensorRef.from_wire(raw),
            release_fn=self._make_shm_releaser(batch_scope),
            deferred_release_fn=self._make_deferred_shm_releaser(batch_scope),
        )

    def open_blob(self, ref: BlobRef, *, release: bool | None = None) -> SharedBlob:
        """既存の ``BlobRef`` をゼロコピーで開く。

        Args:
            ref: ホストから受け取った記述子。
            release: クローズ時のリース解放有無。

        Returns:
            コンテキストマネージャー対応の ``SharedBlob``。
        """
        should_release = ref.session_owned if release is None else release
        batch_scope = self._active_batch_scope() if should_release else None
        return SharedBlob(
            ref,
            release_fn=self._make_shm_releaser(batch_scope) if should_release else None,
            deferred_release_fn=(
                self._make_deferred_shm_releaser(batch_scope) if should_release else None
            ),
        )

    def open_tensor(self, ref: TensorRef, *, release: bool | None = None) -> SharedTensor:
        """既存の ``TensorRef`` をゼロコピーで開く。

        Args:
            ref: ホストから受け取ったテンソル記述子。
            release: クローズ時のリース解放有無。

        Returns:
            コンテキストマネージャー対応の ``SharedTensor``。
        """
        should_release = ref.blob.session_owned if release is None else release
        batch_scope = self._active_batch_scope() if should_release else None
        return SharedTensor(
            ref,
            release_fn=self._make_shm_releaser(batch_scope) if should_release else None,
            deferred_release_fn=(
                self._make_deferred_shm_releaser(batch_scope) if should_release else None
            ),
        )

    def _auto_release_shm(self, lease_id: str) -> bool:
        """ファイナライザ経路でも安全に呼べるベストエフォートリース解放。

        Args:
            lease_id: 解放対象リース ID。

        Returns:
            解放要求を送信または完了した場合 ``True``、切断済みやエラー時 ``False``。
        """
        if self._try_defer_batch_shm_release(lease_id):
            return True
        # _reader_thread 上や _lock 保持中の再入で自己デッドロックしないようキューへ逃がす。
        if threading.current_thread() is self._reader_thread or self._lock.locked():
            if self._closed:
                return False
            self._deferred_shm_queue.put(lease_id)
            return True
        try:
            return self.release_shm(lease_id)
        except (OSError, VivariumConnectionError, VivariumSharedMemoryError, RuntimeError):
            return False

    def release_shm(self, lease_id: str) -> bool:
        """ホスト側へセッション所有リースの解放を要求する。

        Args:
            lease_id: 解放対象リース ID。

        Returns:
            ホストが解放した場合 ``True``。
        """
        if self._try_defer_batch_shm_release(lease_id):
            return True
        raw = self.call_raw("rpc.shm.release", {"leaseId": lease_id})
        return bool(raw.get("released", False)) if isinstance(raw, dict) else False

    def add_event_listener(self, cb: EventCallback) -> Callable[[], None]:
        """イベントコールバックを登録し、解除関数を返す。

        Args:
            cb: ``(topic, payload)`` を受け取るコールバック。

        Returns:
            登録解除用の関数。
        """
        with self._lock:
            self._event_listeners.append(cb)

        def _unsubscribe() -> None:
            """イベントリスナーの登録を解除する。"""
            self.remove_event_listener(cb)

        return _unsubscribe

    def remove_event_listener(self, cb: EventCallback) -> bool:
        """登録済みイベントコールバックを解除する。

        Args:
            cb: 解除対象のコールバック。

        Returns:
            解除できた場合 ``True``。
        """
        with self._lock:
            try:
                self._event_listeners.remove(cb)
                return True
            except ValueError:
                return False

    def poll_event(self, timeout: float | None = 0.0) -> tuple[str, Any] | None:
        """受信済みイベントを 1 件取り出す。

        Args:
            timeout: 待機秒数（``0`` は非ブロッキング、``None`` は無期限）。

        Returns:
            ``(topic, payload)`` タプル。未着時は ``None``。
        """
        try:
            if timeout is None:
                return self._event_queue.get()
            if timeout <= 0:
                return self._event_queue.get_nowait()
            return self._event_queue.get(timeout=timeout)
        except queue.Empty:
            return None

    async def poll_event_async(self, timeout: float | None = 0.0) -> tuple[str, Any] | None:
        """スレッドを占有せずに受信済みイベントを 1 件取り出す。

        Args:
            timeout: 待機秒数（``0`` は非ブロッキング、``None`` は無期限）。

        Returns:
            ``(topic, payload)`` タプル。タイムアウトまたは切断済み空キュー時は ``None``。
        """
        try:
            return self._event_queue.get_nowait()
        except queue.Empty:
            pass
        if timeout is not None and timeout <= 0:
            return None
        deadline = None if timeout is None else time.monotonic() + timeout
        while True:
            with self._event_cond:
                try:
                    return self._event_queue.get_nowait()
                except queue.Empty:
                    pass
                if self._closed:
                    return None
                waiter: concurrent.futures.Future[None] = concurrent.futures.Future()
                self._async_event_waiters.append(waiter)
            try:
                if deadline is None:
                    await asyncio.wrap_future(waiter)
                else:
                    remaining = deadline - time.monotonic()
                    if remaining <= 0:
                        return None
                    await asyncio.wait_for(asyncio.wrap_future(waiter), timeout=remaining)
            except TimeoutError:
                return None
            finally:
                with self._event_cond:
                    if waiter in self._async_event_waiters:
                        self._async_event_waiters.remove(waiter)

    def close(self) -> None:
        """トランスポートを閉じて待機中の呼び出しを失敗させる。"""
        with self._lock:
            self._closed = True
        self._transport.close()
        self._fail_all(VivariumConnectionError("接続が閉じられました。"))


class TransactionContext:
    """同期バッチ／対話型トランザクション用コンテキストマネージャー。"""

    def __init__(self, conn: RpcConnection, label: str, *, interactive: bool) -> None:
        self._conn = conn
        self._label = label
        self._interactive = interactive
        self._scope: _TxScope | None = None
        self._token: contextvars.Token[_TxScope | None] | None = None

    def __enter__(self) -> Self:
        scope = _TxScope(self._label, interactive=self._interactive)
        token = self._conn._attach_tx_scope(scope)
        try:
            self._conn._start_tx_scope(scope)
        except BaseException:
            self._conn._detach_tx_scope(token)
            raise
        self._scope = scope
        self._token = token
        return self

    def __exit__(
        self,
        exc_type: type[BaseException] | None,
        _exc: BaseException | None,
        _tb: TracebackType | None,
    ) -> None:
        scope = self._scope
        token = self._token
        self._scope = None
        self._token = None
        if scope is None:
            return
        try:
            if exc_type is None:
                self._conn._finish_tx_scope(scope, commit=True)
            else:
                # 元のユーザー例外をロールバック競合（-32004）や切断エラーで上書きしない。
                with contextlib.suppress(VivariumTransactionError, VivariumConnectionError):
                    self._conn._finish_tx_scope(scope, commit=False)
        finally:
            if token is not None:
                self._conn._detach_tx_scope(token)


class AsyncTransactionContext:
    """非同期（asyncio）バッチ／対話型トランザクション用コンテキストマネージャー。"""

    def __init__(self, conn: RpcConnection, label: str, *, interactive: bool) -> None:
        self._conn = conn
        self._label = label
        self._interactive = interactive
        self._scope: _TxScope | None = None
        self._token: contextvars.Token[_TxScope | None] | None = None

    async def __aenter__(self) -> Self:
        scope = _TxScope(self._label, interactive=self._interactive)
        token = self._conn._attach_tx_scope(scope)
        try:
            await self._conn._start_tx_scope_async(scope)
        except BaseException:
            self._conn._detach_tx_scope(token)
            raise
        self._scope = scope
        self._token = token
        return self

    async def __aexit__(
        self,
        exc_type: type[BaseException] | None,
        _exc: BaseException | None,
        _tb: TracebackType | None,
    ) -> None:
        scope = self._scope
        token = self._token
        self._scope = None
        self._token = None
        if scope is None:
            return
        try:
            if exc_type is None:
                await self._conn._finish_tx_scope_async(scope, commit=True)
            else:
                with contextlib.suppress(VivariumTransactionError, VivariumConnectionError):
                    await self._conn._finish_tx_scope_async(scope, commit=False)
        finally:
            if token is not None:
                self._conn._detach_tx_scope(token)
