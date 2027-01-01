"""vivarium-cpp Python ゲスト SDK のゼロコピー共有メモリ・DLPack 実装。"""

from __future__ import annotations

import contextlib
import ctypes
import importlib
import mmap
import sys
import threading
import weakref
from collections.abc import Callable
from dataclasses import dataclass
from typing import Any, Self, cast

from ._errors import VivariumSharedMemoryError

# dtype: (itemsize, memoryview format, numpy typestr, dlpack code, dlpack bits)
_DTYPE_INFO: dict[str, tuple[int, str, str, int, int]] = {
    "bool": (1, "?", "|b1", 6, 8),
    "i8": (1, "b", "|i1", 0, 8),
    "i16": (2, "h", "<i2", 0, 16),
    "i32": (4, "i", "<i4", 0, 32),
    "i64": (8, "q", "<i8", 0, 64),
    "u8": (1, "B", "|u1", 1, 8),
    "u16": (2, "H", "<u2", 1, 16),
    "u32": (4, "I", "<u4", 1, 32),
    "u64": (8, "Q", "<u8", 1, 64),
    "f16": (2, "e", "<f2", 2, 16),
    "bf16": (2, "", "", 4, 16),
    "f32": (4, "f", "<f4", 2, 32),
    "f64": (8, "d", "<f8", 2, 64),
}


@dataclass(slots=True)
class BlobRef:
    """ゼロコピー共有メモリバイトバッファのワイヤ記述子。"""

    lease_id: str
    map_kind: str
    map_path: str
    offset_bytes: int
    byte_length: int
    read_only: bool
    session_owned: bool = False

    def to_wire(self) -> dict[str, Any]:
        """JSON-RPC 送信用の辞書へ変換する。

        Returns:
            camelCase キーを持つ辞書。
        """
        return {
            "leaseId": self.lease_id,
            "mapKind": self.map_kind,
            "mapPath": self.map_path,
            "offsetBytes": self.offset_bytes,
            "byteLength": self.byte_length,
            "readOnly": self.read_only,
            "sessionOwned": self.session_owned,
        }

    @classmethod
    def from_wire(cls, raw: dict[str, Any]) -> BlobRef:
        """JSON-RPC 辞書から BlobRef を復元する。

        Args:
            raw: ホストまたは ``to_wire`` から得られた辞書。

        Returns:
            復元された ``BlobRef`` インスタンス。
        """
        return cls(
            lease_id=str(raw["leaseId"]),
            map_kind=str(raw["mapKind"]),
            map_path=str(raw["mapPath"]),
            offset_bytes=int(raw["offsetBytes"]),
            byte_length=int(raw["byteLength"]),
            read_only=bool(raw["readOnly"]),
            session_owned=bool(raw.get("sessionOwned", False)),
        )


@dataclass(slots=True)
class TensorRef:
    """DLPack 互換 N 次元共有メモリテンソルのワイヤ記述子。"""

    blob: BlobRef
    dtype: str
    shape: list[int]
    byte_strides: list[int]

    def to_wire(self) -> dict[str, Any]:
        """JSON-RPC 送信用の辞書へ変換する。

        Returns:
            ``blob``, ``dtype``, ``shape``, ``byteStrides`` を含む辞書。
        """
        return {
            "blob": self.blob.to_wire(),
            "dtype": self.dtype,
            "shape": list(self.shape),
            "byteStrides": list(self.byte_strides),
        }

    @classmethod
    def from_wire(cls, raw: dict[str, Any]) -> TensorRef:
        """JSON-RPC 辞書から TensorRef を復元する。

        Args:
            raw: ホストまたは ``to_wire`` から得られた辞書。

        Returns:
            復元された ``TensorRef`` インスタンス。
        """
        return cls(
            blob=BlobRef.from_wire(raw["blob"]),
            dtype=str(raw["dtype"]),
            shape=[int(x) for x in raw["shape"]],
            byte_strides=[int(x) for x in raw["byteStrides"]],
        )


class _PyBuffer(ctypes.Structure):
    """CPython ``Py_buffer`` 構造体ミラー。"""

    _fields_ = [
        ("buf", ctypes.c_void_p),
        ("obj", ctypes.py_object),
        ("len", ctypes.c_ssize_t),
        ("itemsize", ctypes.c_ssize_t),
        ("readonly", ctypes.c_int),
        ("ndim", ctypes.c_int),
        ("format", ctypes.c_char_p),
        ("shape", ctypes.POINTER(ctypes.c_ssize_t)),
        ("strides", ctypes.POINTER(ctypes.c_ssize_t)),
        ("suboffsets", ctypes.POINTER(ctypes.c_ssize_t)),
        ("internal", ctypes.c_void_p),
    ]


_PyObject_GetBuffer = ctypes.pythonapi.PyObject_GetBuffer
_PyObject_GetBuffer.argtypes = [ctypes.py_object, ctypes.POINTER(_PyBuffer), ctypes.c_int]
_PyObject_GetBuffer.restype = ctypes.c_int
_PyBuffer_Release = ctypes.pythonapi.PyBuffer_Release
_PyBuffer_Release.argtypes = [ctypes.POINTER(_PyBuffer)]
_PyBuffer_Release.restype = None


def _memoryview_address(mv: memoryview) -> int:
    """読み取り専用・書き込み可能双方の memoryview から先頭アドレスを取得する。

    Args:
        mv: 生存中の共有メモリ ``memoryview``。

    Returns:
        先頭バイトの整数メモリアドレス。
    """
    pb = _PyBuffer()
    # PyBUF_SIMPLE (0) は ctypes.from_buffer が失敗する読み取り専用 mmap でも成功する。
    rc = _PyObject_GetBuffer(mv, ctypes.byref(pb), 0)
    if rc != 0:
        raise VivariumSharedMemoryError(-32005, "PyObject_GetBuffer に失敗しました。")
    try:
        addr = pb.buf
        if pb.len == 0 and not addr:
            return 0
        if not addr:
            raise VivariumSharedMemoryError(-32005, "共有メモリバッファアドレスが null です。")
        return int(addr)
    finally:
        _PyBuffer_Release(ctypes.byref(pb))


class _DLDevice(ctypes.Structure):
    """DLPack ``DLDevice`` 構造体。"""

    _fields_ = [("device_type", ctypes.c_int32), ("device_id", ctypes.c_int32)]


class _DLDataType(ctypes.Structure):
    """DLPack ``DLDataType`` 構造体。"""

    _fields_ = [
        ("code", ctypes.c_uint8),
        ("bits", ctypes.c_uint8),
        ("lanes", ctypes.c_uint16),
    ]


class _DLTensor(ctypes.Structure):
    """DLPack ``DLTensor`` 構造体。"""

    _fields_ = [
        ("data", ctypes.c_void_p),
        ("device", _DLDevice),
        ("ndim", ctypes.c_int32),
        ("dtype", _DLDataType),
        ("shape", ctypes.POINTER(ctypes.c_int64)),
        ("strides", ctypes.POINTER(ctypes.c_int64)),
        ("byte_offset", ctypes.c_uint64),
    ]


class _DLManagedTensor(ctypes.Structure):
    """DLPack ``DLManagedTensor`` 構造体。"""


_DeleterFn = ctypes.CFUNCTYPE(None, ctypes.POINTER(_DLManagedTensor))
_DLManagedTensor._fields_ = [
    ("dl_tensor", _DLTensor),
    ("manager_ctx", ctypes.c_void_p),
    ("deleter", _DeleterFn),
]

_PYCAPSULE_DESTRUCTOR = ctypes.CFUNCTYPE(None, ctypes.c_void_p)
_PyCapsule_New = ctypes.pythonapi.PyCapsule_New
_PyCapsule_New.argtypes = [ctypes.c_void_p, ctypes.c_char_p, _PYCAPSULE_DESTRUCTOR]
_PyCapsule_New.restype = ctypes.py_object
_PyCapsule_IsValid = ctypes.pythonapi.PyCapsule_IsValid
_PyCapsule_IsValid.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
_PyCapsule_IsValid.restype = ctypes.c_int
_PyCapsule_GetPointer = ctypes.pythonapi.PyCapsule_GetPointer
_PyCapsule_GetPointer.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
_PyCapsule_GetPointer.restype = ctypes.c_void_p

# DLManagedTensor が解放されるまで ctypes バッファと memoryview ピンを生かす所有テーブル。
_LIVE_DLPACK_LOCK = threading.Lock()
_LIVE_DLPACK_OWNERS: dict[int, tuple[Any, Any, Any, memoryview]] = {}


def _pop_dlpack_owner(addr: int) -> None:
    """指定アドレスの DLPack 所有エントリを外し、ロック外で memoryview を解放する。

    Args:
        addr: ``_DLManagedTensor`` 構造体の先頭アドレス。
    """
    with _LIVE_DLPACK_LOCK:
        entry = _LIVE_DLPACK_OWNERS.pop(addr, None)
    if entry is not None:
        _managed, _shape, _strides, mv = entry
        # mmap ファイナライザとのロック反転を避けるためロック外で解放する。
        mv.release()


@_DeleterFn
def _dlpack_deleter(ptr: Any) -> None:
    """DLPack 消費側がテンソルを破棄したときに呼ばれるデリータ。

    Args:
        ptr: 解放対象の ``_DLManagedTensor`` ポインタ。
    """
    if not ptr:
        return
    addr = ctypes.cast(ptr, ctypes.c_void_p).value
    if addr is not None:
        _pop_dlpack_owner(addr)


@_PYCAPSULE_DESTRUCTOR
def _pycapsule_destructor(capsule_ptr: int | None) -> None:
    """未消費のまま GC された ``dltensor`` PyCapsule を解放するデストラクタ。

    Args:
        capsule_ptr: 対象 PyCapsule の生ポインタ。
    """
    if not capsule_ptr:
        return
    # 消費済みカプセルは "used_dltensor" へ改名されるため、未消費時のみ解放する。
    if not _PyCapsule_IsValid(capsule_ptr, b"dltensor"):
        return
    ptr = _PyCapsule_GetPointer(capsule_ptr, b"dltensor")
    if ptr:
        _pop_dlpack_owner(int(ptr))


def _finalize_deferred_blob(
    mm_ref: weakref.ReferenceType[mmap.mmap],
    file_obj: Any,
    release_fn: Callable[[str], object] | None,
    lease_id: str,
) -> None:
    """エクスポート済みビュー回収後にファイルハンドルとリースを遅延解放する。

    Args:
        mm_ref: 対象 ``mmap.mmap`` への弱参照。
        file_obj: ファイルバックドマッピングのファイルオブジェクト。
        release_fn: ホストへリース解放を通知する任意のコールバック。
        lease_id: 解放対象のリース識別子。
    """
    mm_obj = mm_ref()
    if mm_obj is not None:
        try:
            mm_obj.close()
        except BufferError:
            return
    if file_obj is not None:
        with contextlib.suppress(OSError):
            file_obj.close()
    if release_fn is not None:
        release_fn(lease_id)


def _validate_blob_ref(ref: BlobRef) -> None:
    """``BlobRef`` の境界値と OS マッピング種別を検証する。

    Args:
        ref: 検証対象の ``BlobRef``。
    """
    if ref.offset_bytes < 0 or ref.byte_length < 0:
        raise VivariumSharedMemoryError(-32005, "BlobRef の境界値が不正です。")
    if ref.byte_length == 0 and ref.map_kind == "empty":
        return
    if ref.map_kind == "win_named":
        if sys.platform != "win32":
            raise VivariumSharedMemoryError(-32005, "win_named は Windows 専用です。")
    elif ref.map_kind != "file":
        raise VivariumSharedMemoryError(-32005, f"未対応の mapKind: '{ref.map_kind}'")


def _validate_tensor_ref(ref: TensorRef) -> int:
    """``TensorRef`` の dtype・形状・ストライド・境界を検証する。

    Args:
        ref: 検証対象の ``TensorRef``。

    Returns:
        要素 1 個あたりのバイト幅（``itemsize``）。
    """
    info = _DTYPE_INFO.get(ref.dtype)
    if info is None:
        raise VivariumSharedMemoryError(-32005, f"未対応の dtype: '{ref.dtype}'")
    itemsize = info[0]
    _validate_blob_ref(ref.blob)
    if itemsize > 1 and ref.blob.offset_bytes % itemsize != 0:
        raise VivariumSharedMemoryError(
            -32005,
            f"テンソルの offset_bytes ({ref.blob.offset_bytes}) が"
            f"要素サイズ ({itemsize}) に整列していません。",
        )
    if len(ref.byte_strides) != len(ref.shape):
        raise VivariumSharedMemoryError(
            -32005,
            "byte_strides と shape の次元数が一致しません。",
        )
    for dim in ref.shape:
        if dim < 0:
            raise VivariumSharedMemoryError(-32005, f"負のテンソル次元: {dim}")
    for stride in ref.byte_strides:
        if stride < 0 or stride % itemsize != 0:
            raise VivariumSharedMemoryError(-32005, f"不正な byte_stride: {stride}")
    if 0 not in ref.shape:
        max_offset = sum(
            (dim - 1) * stride
            for dim, stride in zip(ref.shape, ref.byte_strides, strict=True)
            if dim > 1
        )
        if max_offset + itemsize > ref.blob.byte_length:
            raise VivariumSharedMemoryError(
                -32005,
                "テンソル領域が BlobRef.byte_length を超過しています。",
            )
    return itemsize


def _open_mmap(ref: BlobRef) -> tuple[mmap.mmap, Any]:
    """``BlobRef`` が指す OS 共有メモリをマップする。

    Args:
        ref: マップ対象の ``BlobRef``。

    Returns:
        ``(mmap_object, optional_file_object)`` のタプル。
    """
    _validate_blob_ref(ref)
    total = ref.offset_bytes + ref.byte_length
    try:
        if ref.map_kind == "win_named":
            if sys.platform != "win32":
                raise VivariumSharedMemoryError(-32005, "win_named は Windows 専用です。")
            access = mmap.ACCESS_READ if ref.read_only else mmap.ACCESS_WRITE
            return mmap.mmap(-1, total, tagname=ref.map_path, access=access), None
        mode = "rb" if ref.read_only else "r+b"
        f = open(ref.map_path, mode)  # noqa: SIM115
        try:
            access = mmap.ACCESS_READ if ref.read_only else mmap.ACCESS_WRITE
            return mmap.mmap(f.fileno(), total, access=access), f
        except Exception:
            f.close()
            raise
    except VivariumSharedMemoryError:
        raise
    except (OSError, ValueError) as exc:
        raise VivariumSharedMemoryError(
            -32005,
            f"共有メモリのマップに失敗しました: {exc}",
        ) from exc


def _is_c_contiguous(shape: list[int], byte_strides: list[int], itemsize: int) -> bool:
    """ストライド配列が C 連続（row-major）レイアウトかどうか判定する。

    Args:
        shape: テンソル形状。
        byte_strides: 各次元のバイトストライド。
        itemsize: 要素 1 個あたりのバイト幅。

    Returns:
        C 連続であれば ``True``。
    """
    expected = itemsize
    for dim, stride in zip(reversed(shape), reversed(byte_strides), strict=True):
        if dim > 1 and stride != expected:
            return False
        expected *= dim
    return True


class SharedBlob:
    """コンテキストマネージャー対応のゼロコピー共有メモリバイトビュー。"""

    def __init__(
        self,
        ref: BlobRef,
        release_fn: Callable[[str], object] | None = None,
        *,
        deferred_release_fn: Callable[[str], object] | None = None,
    ) -> None:
        _validate_blob_ref(ref)
        self.ref = ref
        self._release_fn = release_fn
        self._deferred_release_fn = (
            deferred_release_fn if deferred_release_fn is not None else release_fn
        )
        # OS mmap は 0 バイト領域を拒否するため空バッファはマップせずに仮想管理する。
        if ref.byte_length == 0:
            self._mm: mmap.mmap | None = None
            self._file: Any = None
        else:
            self._mm, self._file = _open_mmap(ref)
        self._closed = False
        self._release_on_exit = release_fn is not None

    def as_memoryview(self) -> memoryview:
        """論理範囲全体を指すゼロコピー memoryview を返す。

        Returns:
            コピーなしの ``memoryview``。
        """
        if self._closed:
            raise VivariumSharedMemoryError(-32005, "SharedBlob は既に閉じられています。")
        if self.ref.byte_length == 0:
            return memoryview(b"") if self.ref.read_only else memoryview(bytearray())
        if self._mm is None:
            raise VivariumSharedMemoryError(-32005, "SharedBlob は既に閉じられています。")
        mv = memoryview(self._mm)
        start = self.ref.offset_bytes
        return mv[start : start + self.ref.byte_length]

    def read_bytes(self) -> bytes:
        """バッファ全体を bytes として読み出す。

        Returns:
            論理サイズ分のバイト列コピー。
        """
        with self.as_memoryview() as mv:
            return mv.tobytes()

    def write_bytes(self, data: bytes | bytearray | memoryview) -> None:
        """先頭からバイト列を書き込む。

        Args:
            data: 書き込むバイト列またはバッファ。
        """
        if self.ref.read_only:
            raise VivariumSharedMemoryError(-32005, "SharedBlob は読み取り専用です。")
        with self.as_memoryview() as mv, memoryview(data) as src:
            if src.nbytes > self.ref.byte_length:
                raise VivariumSharedMemoryError(-32005, "書き込みサイズが上限を超えています。")
            if src.nbytes == 0:
                return
            if src.c_contiguous:
                if src.ndim == 1 and src.format == "B":
                    mv[: src.nbytes] = src
                else:
                    with src.cast("B") as flat:
                        mv[: flat.nbytes] = flat
            else:
                raw = src.tobytes()
                mv[: len(raw)] = raw

    def flush(self) -> None:
        """書き込み内容を OS マッピングへフラッシュする。"""
        if not self._closed and self._mm is not None and not self.ref.read_only:
            self._mm.flush()

    def close(self, *, release: bool | None = None) -> None:
        """マッピングを閉じ、必要に応じてホストリースを解放する。

        Args:
            release: 終了時にリース解放するかの上書きフラグ。
        """
        if self._closed:
            return
        self._closed = True
        do_release = self._release_on_exit if release is None else release
        mm = self._mm
        file_obj = self._file
        release_fn = self._release_fn if do_release else None
        self._mm = None
        self._file = None
        self._release_fn = None
        if mm is None:
            if file_obj is not None:
                file_obj.close()
            if release_fn is not None:
                release_fn(self.ref.lease_id)
            return
        try:
            mm.close()
        except BufferError:
            # NumPy / DLPack ビュー生存中は閉じずに GC 回収後へ遅延させる。
            deferred_fn = self._deferred_release_fn if do_release else None
            weakref.finalize(
                mm,
                _finalize_deferred_blob,
                weakref.ref(mm),
                file_obj,
                deferred_fn,
                self.ref.lease_id,
            )
            return
        if file_obj is not None:
            file_obj.close()
        if release_fn is not None:
            release_fn(self.ref.lease_id)

    def __enter__(self) -> Self:
        return self

    def __exit__(self, *_exc: object) -> None:
        self.close()

    async def __aenter__(self) -> Self:
        return self

    async def __aexit__(self, *_exc: object) -> None:
        self.close()


class SharedTensor:
    """NumPy および DLPack ゼロコピー連携に対応した N 次元共有メモリテンソルビュー。"""

    def __init__(
        self,
        ref: TensorRef,
        release_fn: Callable[[str], object] | None = None,
        *,
        deferred_release_fn: Callable[[str], object] | None = None,
    ) -> None:
        _validate_tensor_ref(ref)
        self.ref = ref
        self._blob = SharedBlob(
            ref.blob,
            release_fn=release_fn,
            deferred_release_fn=deferred_release_fn,
        )
        self._closed = False

    @property
    def __array_interface__(self) -> dict[str, Any]:
        """NumPy v3 array interface を返す。

        Returns:
            形状・ストライド・typestr・バッファビューを含む辞書。
        """
        if self._closed:
            raise VivariumSharedMemoryError(-32005, "SharedTensor は既に閉じられています。")
        _validate_tensor_ref(self.ref)
        _itemsize, _fmt, typestr, _dl_code, _dl_bits = _DTYPE_INFO[self.ref.dtype]
        if not typestr:
            raise VivariumSharedMemoryError(
                -32005,
                f"dtype '{self.ref.dtype}' は標準 NumPy __array_interface__ に"
                "直接変換できません。__dlpack__ を使用してください。",
            )
        return {
            "version": 3,
            "shape": tuple(self.ref.shape),
            "strides": tuple(self.ref.byte_strides),
            "typestr": typestr,
            "data": self._blob.as_memoryview(),
        }

    def __dlpack_device__(self) -> tuple[int, int]:
        """DLPack デバイス情報 (kDLCPU, 0) を返す。

        Returns:
            CPU デバイス識別タプル ``(1, 0)``。
        """
        return (1, 0)

    def __dlpack__(self, *, stream: Any = None) -> Any:
        """ゼロコピーの dltensor PyCapsule をエクスポートする。

        Args:
            stream: DLPack 互換ストリーム引数（CPU 共有メモリでは未使用）。

        Returns:
            ``b"dltensor"`` という名前の PyCapsule。
        """
        if self._closed:
            raise VivariumSharedMemoryError(-32005, "SharedTensor は既に閉じられています。")
        itemsize = _validate_tensor_ref(self.ref)
        _itemsize, _fmt, _typestr, dl_code, dl_bits = _DTYPE_INFO[self.ref.dtype]
        ndim = len(self.ref.shape)
        c_shape = (ctypes.c_int64 * max(ndim, 1))(*self.ref.shape)
        elem_strides = [s // itemsize for s in self.ref.byte_strides]
        c_strides = (ctypes.c_int64 * max(ndim, 1))(*elem_strides)
        mv = self._blob.as_memoryview()
        addr_data = _memoryview_address(mv)
        managed = _DLManagedTensor()
        managed.dl_tensor = _DLTensor(
            data=addr_data,
            device=_DLDevice(1, 0),
            ndim=ndim,
            dtype=_DLDataType(dl_code, dl_bits, 1),
            shape=(ctypes.cast(c_shape, ctypes.POINTER(ctypes.c_int64)) if ndim > 0 else None),
            strides=(ctypes.cast(c_strides, ctypes.POINTER(ctypes.c_int64)) if ndim > 0 else None),
            byte_offset=0,
        )
        managed.manager_ctx = None
        managed.deleter = _dlpack_deleter
        ptr = ctypes.byref(managed)
        addr = ctypes.addressof(managed)
        with _LIVE_DLPACK_LOCK:
            _LIVE_DLPACK_OWNERS[addr] = (managed, c_shape, c_strides, mv)
        try:
            return _PyCapsule_New(
                ctypes.cast(ptr, ctypes.c_void_p),
                b"dltensor",
                _pycapsule_destructor,
            )
        except Exception:
            _pop_dlpack_owner(addr)
            raise

    def as_memoryview(self) -> memoryview:
        """型・形状付きのゼロコピー memoryview を返す。

        Returns:
            フォーマット済み（連続配列時は形状付き）の ``memoryview``。
        """
        if self._closed:
            raise VivariumSharedMemoryError(-32005, "SharedTensor は既に閉じられています。")
        itemsize = _validate_tensor_ref(self.ref)
        _itemsize, fmt, _typestr, _dl_code, _dl_bits = _DTYPE_INFO[self.ref.dtype]
        if not fmt:
            raise VivariumSharedMemoryError(
                -32005,
                f"dtype '{self.ref.dtype}' は標準 memoryview に"
                "直接変換できません。__dlpack__ を使用してください。",
            )
        raw = self._blob.as_memoryview()
        if fmt == "e" and sys.version_info < (3, 12):
            return raw
        total_elems = 1
        for dim in self.ref.shape:
            total_elems *= dim
        if total_elems * itemsize == raw.nbytes:
            is_contig = _is_c_contiguous(self.ref.shape, self.ref.byte_strides, itemsize)
            # CPython 3.11+ は shape=() の 0 次元スカラー memoryview も正規に生成できる。
            if fmt != "e" and is_contig:
                try:
                    return cast(Any, raw).cast(fmt, shape=tuple(self.ref.shape))
                except (TypeError, ValueError):
                    pass
            return cast(Any, raw).cast(fmt)
        return raw

    def as_numpy(self) -> Any:
        """NumPy ndarray のゼロコピービューを生成する（numpy 導入時）。

        Returns:
            読み取り専用設定を反映した NumPy ``ndarray``。
        """
        np: Any = importlib.import_module("numpy")

        if self._closed:
            raise VivariumSharedMemoryError(-32005, "SharedTensor は既に閉じられています。")
        itemsize = _validate_tensor_ref(self.ref)
        _itemsize, _fmt, typestr, _dl_code, _dl_bits = _DTYPE_INFO[self.ref.dtype]
        if not typestr:
            raise VivariumSharedMemoryError(
                -32005,
                f"dtype '{self.ref.dtype}' は標準 NumPy ndarray に"
                "直接変換できません。__dlpack__ を使用してください。",
            )
        mv = self._blob.as_memoryview()
        arr = np.frombuffer(mv, dtype=np.dtype(typestr), count=len(mv) // itemsize)
        return np.lib.stride_tricks.as_strided(
            arr,
            shape=tuple(self.ref.shape),
            strides=tuple(self.ref.byte_strides),
            writeable=not self.ref.blob.read_only,
        )

    def flush(self) -> None:
        """書き込み内容を OS マッピングへフラッシュする。"""
        self._blob.flush()

    def close(self, *, release: bool | None = None) -> None:
        """テンソルビューを閉じ、必要に応じてホストリースを解放する。

        Args:
            release: 終了時にリース解放するかの上書きフラグ。
        """
        if self._closed:
            return
        self._closed = True
        self._blob.close(release=release)

    def __enter__(self) -> Self:
        return self

    def __exit__(self, *_exc: object) -> None:
        self.close()

    async def __aenter__(self) -> Self:
        return self

    async def __aexit__(self, *_exc: object) -> None:
        self.close()
