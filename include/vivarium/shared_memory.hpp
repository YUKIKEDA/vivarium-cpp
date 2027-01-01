/**
 * @file shared_memory.hpp
 * @brief 1 リース = 1 OS マッピングのゼロコピー共有メモリ（Blob / Tensor / DLPack 互換）API です。
 */
#pragma once

#include "vivarium/errors.hpp"
#include "vivarium/export.hpp"
#include "vivarium/schema.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace vivarium {

/**
 * @brief DLPack / NumPy 相互運用の標準テンソル要素型です。
 */
enum class DType {
    F16,
    BF16,
    F32,
    F64,
    I8,
    U8,
    I16,
    U16,
    I32,
    U32,
    I64,
    U64,
    Bool,
};

/**
 * @brief IEEE 754 binary16（`f16`）の 2 バイトストレージ表現です。
 */
struct Float16 {
    /// @brief 生 16-bit IEEE 754 half パターン。
    std::uint16_t bits = 0;

    /// @brief `float` から `f16`（round-to-nearest-even）へ変換します。
    /// @param value 変換元単精度浮動小数点値。
    /// @return 変換後の @ref Float16 。
    [[nodiscard]] VIVARIUM_API static Float16 from_float(float value) noexcept;

    /// @brief `f16` から `float` へ変換します。
    /// @return 復元された単精度浮動小数点値。
    [[nodiscard]] VIVARIUM_API float to_float() const noexcept;

    /// @brief ビット列の等価比較を行います。
    /// @param other 比較対象。
    /// @return ビット列が一致すれば `true`。
    bool operator==(const Float16& other) const = default;
};

/**
 * @brief bfloat16（`bf16`）の 2 バイトストレージ表現です。
 */
struct BFloat16 {
    /// @brief 生 16-bit bfloat16 パターン（`float` 上位 16 bit）。
    std::uint16_t bits = 0;

    /// @brief `float` から `bf16`（round-to-nearest-even）へ変換します。
    /// @param value 変換元単精度浮動小数点値。
    /// @return 変換後の @ref BFloat16 。
    [[nodiscard]] VIVARIUM_API static BFloat16 from_float(float value) noexcept;

    /// @brief `bf16` から `float` へ変換します。
    /// @return 復元された単精度浮動小数点値。
    [[nodiscard]] VIVARIUM_API float to_float() const noexcept;

    /// @brief ビット列の等価比較を行います。
    /// @param other 比較対象。
    /// @return ビット列が一致すれば `true`。
    bool operator==(const BFloat16& other) const = default;
};

/**
 * @brief @ref DType のワイヤ名を取得します。
 * @param dtype 対象要素型。
 * @return `"f32"` などの正規文字列。
 */
[[nodiscard]] VIVARIUM_API std::string_view dtype_wire_name(DType dtype) noexcept;

/**
 * @brief ワイヤ名から @ref DType を解析します。
 * @param name 要素型名。
 * @return 解析済み @ref DType 。
 * @throws RpcException 未知の要素型名の場合（@ref ErrorCode::SharedMemoryError ）。
 */
[[nodiscard]] VIVARIUM_API DType parse_dtype(std::string_view name);

/**
 * @brief @ref DType の 1 要素あたりバイト数を返します。
 * @param dtype 対象要素型。
 * @return バイト数。
 */
[[nodiscard]] VIVARIUM_API std::size_t dtype_byte_size(DType dtype) noexcept;

/**
 * @brief C++ 数値型から @ref DType を導出する特性テンプレートです。
 * @tparam T 要素型。
 */
template <typename T> struct DTypeOf {
    /// @brief 既定では未対応要素型。
    static constexpr bool valid = false;
};

/** @brief `Float16` -> `f16` 対応。 */
template <> struct DTypeOf<Float16> {
    static constexpr bool valid = true;
    static constexpr DType value = DType::F16;
};
/** @brief `BFloat16` -> `bf16` 対応。 */
template <> struct DTypeOf<BFloat16> {
    static constexpr bool valid = true;
    static constexpr DType value = DType::BF16;
};

/** @brief `float` -> `f32` 対応。 */
template <> struct DTypeOf<float> {
    static constexpr bool valid = true;
    static constexpr DType value = DType::F32;
};
/** @brief `double` -> `f64` 対応。 */
template <> struct DTypeOf<double> {
    static constexpr bool valid = true;
    static constexpr DType value = DType::F64;
};
/** @brief `int8_t` -> `i8` 対応。 */
template <> struct DTypeOf<std::int8_t> {
    static constexpr bool valid = true;
    static constexpr DType value = DType::I8;
};
/** @brief `uint8_t` -> `u8` 対応。 */
template <> struct DTypeOf<std::uint8_t> {
    static constexpr bool valid = true;
    static constexpr DType value = DType::U8;
};
/** @brief `int16_t` -> `i16` 対応。 */
template <> struct DTypeOf<std::int16_t> {
    static constexpr bool valid = true;
    static constexpr DType value = DType::I16;
};
/** @brief `uint16_t` -> `u16` 対応。 */
template <> struct DTypeOf<std::uint16_t> {
    static constexpr bool valid = true;
    static constexpr DType value = DType::U16;
};
/** @brief `int32_t` -> `i32` 対応。 */
template <> struct DTypeOf<std::int32_t> {
    static constexpr bool valid = true;
    static constexpr DType value = DType::I32;
};
/** @brief `uint32_t` -> `u32` 対応。 */
template <> struct DTypeOf<std::uint32_t> {
    static constexpr bool valid = true;
    static constexpr DType value = DType::U32;
};
/** @brief `int64_t` -> `i64` 対応。 */
template <> struct DTypeOf<std::int64_t> {
    static constexpr bool valid = true;
    static constexpr DType value = DType::I64;
};
/** @brief `uint64_t` -> `u64` 対応。 */
template <> struct DTypeOf<std::uint64_t> {
    static constexpr bool valid = true;
    static constexpr DType value = DType::U64;
};
/** @brief `bool` -> `bool` 対応。 */
template <> struct DTypeOf<bool> {
    static constexpr bool valid = true;
    static constexpr DType value = DType::Bool;
};

/**
 * @brief 共有メモリバイトバッファを指す JSON 転送可能な記述子です。
 */
struct BlobRef {
    /// @brief ホスト一意のリース識別子。
    std::string lease_id;
    /// @brief マッピング種別（`"win_named"` または `"file"`）。
    std::string map_kind;
    /// @brief OS マッピング名または POSIX ファイルパス。
    std::string map_path;
    /// @brief 先頭からのバイトオフセット。
    std::int64_t offset_bytes = 0;
    /// @brief 有効バイト長（0 バイト仮想リース可）。
    std::int64_t byte_length = 0;
    /// @brief ゲスト側で読み取り専用かどうか。
    bool read_only = false;
    /// @brief セッション所有リース（クローズ時に自動解放対象）かどうか。
    bool session_owned = false;

    /**
     * @brief 記述子の等価比較を行います。
     * @param other 比較対象。
     * @return 全フィールド一致時 `true`。
     */
    bool operator==(const BlobRef& other) const = default;
};

/**
 * @brief DLPack 互換の共有メモリテンソル記述子です。
 */
struct TensorRef {
    /// @brief バッキング領域を指す @ref BlobRef 。
    BlobRef blob;
    /// @brief 要素型名（例: `"f32"`）。
    std::string dtype;
    /// @brief 各次元の要素数（0 次元スカラー時は空）。
    std::vector<std::int64_t> shape;
    /// @brief 各次元のバイトストライド。
    std::vector<std::int64_t> byte_strides;

    /**
     * @brief 記述子の等価比較を行います。
     * @param other 比較対象。
     * @return 全フィールド一致時 `true`。
     */
    bool operator==(const TensorRef& other) const = default;
};

/** @brief @ref BlobRef の @ref SchemaTraits 特殊化。 */
template <> struct SchemaTraits<BlobRef> {
    static constexpr bool supported = true;
    static TypeRef describe(SchemaIr&) { return {TypeKind::BlobRef, false, {}, {}, {}}; }
    VIVARIUM_API static nlohmann::json to_json(const BlobRef& ref);
    VIVARIUM_API static BlobRef from_json(const nlohmann::json& j, std::string_view path);
};

/** @brief @ref TensorRef の @ref SchemaTraits 特殊化。 */
template <> struct SchemaTraits<TensorRef> {
    static constexpr bool supported = true;
    static TypeRef describe(SchemaIr&) { return {TypeKind::TensorRef, false, {}, {}, {}}; }
    VIVARIUM_API static nlohmann::json to_json(const TensorRef& ref);
    VIVARIUM_API static TensorRef from_json(const nlohmann::json& j, std::string_view path);
};

class SharedMemoryManager;

/**
 * @brief 参照カウント保護付きの共有メモリバイトバッファビュー（RAII / move-only）です。
 */
class SharedBlob {
  public:
    /// @brief 無効な空ビューを構築します。
    SharedBlob() = default;

    /**
     * @brief 内部リース参照を伴ってビューを構築します。
     * @param descriptor 検証済み @ref BlobRef 。
     * @param base_ptr OS マッピング先頭ポインタ（0 バイト時は `nullptr`）。
     * @param release_fn 破棄時に参照カウントを減算するコールバック。
     */
    VIVARIUM_API SharedBlob(BlobRef descriptor, std::byte* base_ptr,
                            std::function<void()> release_fn);

    SharedBlob(const SharedBlob&) = delete;
    SharedBlob& operator=(const SharedBlob&) = delete;

    /**
     * @brief ムーブコンストラクタ。
     * @param other ムーブ元。
     */
    VIVARIUM_API SharedBlob(SharedBlob&& other) noexcept;

    /**
     * @brief ムーブ代入演算子。
     * @param other ムーブ元。
     * @return 自身への参照。
     */
    VIVARIUM_API SharedBlob& operator=(SharedBlob&& other) noexcept;

    /// @brief 保持中のリース参照を解放します。
    VIVARIUM_API ~SharedBlob();

    /**
     * @brief 記述子を取得します。
     * @return @ref BlobRef 参照。
     */
    [[nodiscard]] const BlobRef& descriptor() const noexcept { return descriptor_; }

    /**
     * @brief 書き込み可能なバイトスパンを取得します。
     * @return ビュー領域スパン。
     * @throws RpcException 読み取り専用または破棄済みの場合。
     */
    [[nodiscard]] VIVARIUM_API std::span<std::byte> span();

    /**
     * @brief 読み取り専用のバイトスパンを取得します。
     * @return ビュー領域スパン。
     */
    [[nodiscard]] VIVARIUM_API std::span<const std::byte> read_only_span() const;

    /**
     * @brief 変更内容を OS マッピングへフラッシュします（必要時）。
     */
    VIVARIUM_API void flush() const;

    /**
     * @brief 明示的にリース参照を解放します（冪等）。
     */
    VIVARIUM_API void close() noexcept;

    /**
     * @brief ビューが有効かどうかを返します。
     * @return 未破棄なら `true`。
     */
    [[nodiscard]] bool valid() const noexcept { return valid_; }

  private:
    /// @brief 記述子。
    BlobRef descriptor_;
    /// @brief マッピング先頭＋オフセット済みアドレス。
    std::byte* data_ptr_ = nullptr;
    /// @brief 参照カウント減算コールバック。
    std::function<void()> release_fn_;
    /// @brief 有効フラグ。
    bool valid_ = false;
};

/**
 * @brief 型安全なゼロコピーテンソルビュー（C 連続レイアウト検証済み、move-only）です。
 * @tparam T 要素型（ @ref DTypeOf で対応必須）。
 */
template <typename T> class SharedTensor {
    static_assert(DTypeOf<T>::valid, "未対応の SharedTensor 要素型です。");

  public:
    /// @brief 無効な空ビューを構築します。
    SharedTensor() = default;

    /**
     * @brief 検証済み記述子とバッキング @ref SharedBlob からビューを構築します。
     * @param descriptor テンソル記述子。
     * @param blob バッキングバッファ。
     */
    SharedTensor(TensorRef descriptor, SharedBlob blob)
        : descriptor_(std::move(descriptor)), blob_(std::move(blob)) {}

    SharedTensor(const SharedTensor&) = delete;
    SharedTensor& operator=(const SharedTensor&) = delete;

    /**
     * @brief ムーブコンストラクタ。
     * @param other ムーブ元。
     */
    SharedTensor(SharedTensor&& other) noexcept = default;

    /**
     * @brief ムーブ代入演算子。
     * @param other ムーブ元。
     * @return 自身への参照。
     */
    SharedTensor& operator=(SharedTensor&& other) noexcept = default;

    /// @brief バッキングリースの参照カウントを解放します。
    ~SharedTensor() = default;

    /**
     * @brief テンソル記述子を取得します。
     * @return @ref TensorRef 参照。
     */
    [[nodiscard]] const TensorRef& descriptor() const noexcept { return descriptor_; }

    /**
     * @brief 書き込み可能な型付き要素スパンを取得します。
     * @return `std::span<T>`。
     * @throws RpcException 読み取り専用または破棄済みの場合。
     */
    [[nodiscard]] std::span<T> span() {
        auto bytes = blob_.span();
        if (bytes.empty()) {
            return {};
        }
        return {reinterpret_cast<T*>(bytes.data()), bytes.size() / sizeof(T)};
    }

    /**
     * @brief 読み取り専用の型付き要素スパンを取得します。
     * @return `std::span<const T>`。
     */
    [[nodiscard]] std::span<const T> read_only_span() const {
        auto bytes = blob_.read_only_span();
        if (bytes.empty()) {
            return {};
        }
        return {reinterpret_cast<const T*>(bytes.data()), bytes.size() / sizeof(T)};
    }

    /**
     * @brief 変更内容を OS マッピングへフラッシュします。
     */
    void flush() const { blob_.flush(); }

    /**
     * @brief 明示的にリース参照を解放します。
     */
    void close() noexcept { blob_.close(); }

  private:
    /// @brief テンソル記述子。
    TensorRef descriptor_;
    /// @brief ピン留め済みバッキングバッファ。
    SharedBlob blob_;
};

/**
 * @brief 1 リース = 1 OS マッピングを管理する参照カウント付き共有メモリマネージャーです。
 *
 * 3 フェーズ確保（ロック内クォータ予約 → ロック外 OS マッピング → ロック内切断再検証＋
 * 初期参照カウント原子的付与）により、並列確保×切断時の Use-After-Free を防ぎます。
 */
class SharedMemoryManager {
  public:
    /**
     * @brief クォータ上限と配置ディレクトリを指定して初期化します。
     * @param max_leases_per_session 1 セッションあたりの最大リース数（0 は無制限）。
     * @param max_bytes_per_session 1 セッションあたりの最大バイト数（0 は無制限）。
     * @param max_total_bytes ホスト全体の最大バイト数（0 は無制限）。
     * @param shm_dir POSIX 共有メモリ配置ディレクトリオーバーライド（空時は自動）。
     * @param instance_id ホスト固有インスタンス ID。
     */
    VIVARIUM_API SharedMemoryManager(std::size_t max_leases_per_session,
                                     std::int64_t max_bytes_per_session,
                                     std::int64_t max_total_bytes, std::string shm_dir,
                                     std::string instance_id);

    SharedMemoryManager(const SharedMemoryManager&) = delete;
    SharedMemoryManager& operator=(const SharedMemoryManager&) = delete;

    /// @brief 全残存マッピングと POSIX バッキングファイルを破棄します。
    VIVARIUM_API ~SharedMemoryManager();

    /**
     * @brief ホスト所有またはセッション所有のバイトバッファを確保してピン留めビューを返します。
     * @param byte_length バイト長（0 以上）。
     * @param client_read_only ゲスト側で読み取り専用にするか。
     * @param owner_session_id 所有セッション ID（0 はホスト所有）。
     * @return ピン留め済み @ref SharedBlob （`ref_count=2` で確保）。
     * @throws RpcException クォータ超過または OS 確保失敗時。
     */
    [[nodiscard]] VIVARIUM_API SharedBlob alloc_blob(std::int64_t byte_length,
                                                     bool client_read_only = false,
                                                     std::uint64_t owner_session_id = 0);

    /**
     * @brief ゲスト
     * RPC（`rpc.shm.alloc`）向けにバイトバッファ記述子のみを確保します（`ref_count=1`）。
     * @param byte_length バイト長。
     * @param read_only 読み取り専用フラグ。
     * @param session_id 所有セッション ID。
     * @return 記述子 @ref BlobRef 。
     */
    [[nodiscard]] VIVARIUM_API BlobRef alloc_guest_blob(std::int64_t byte_length, bool read_only,
                                                        std::uint64_t session_id);

    /**
     * @brief ホスト所有またはセッション所有のテンソルを確保してピン留めビューを返します。
     * @tparam T 要素型（ @ref DTypeOf で対応必須）。
     * @param shape 各次元の要素数（空は 0 次元スカラー）。
     * @param client_read_only ゲスト側で読み取り専用にするか。
     * @param owner_session_id 所有セッション ID（0 はホスト所有）。
     * @return ピン留め済み @ref SharedTensor 。
     */
    template <typename T>
    [[nodiscard]] SharedTensor<T> alloc_tensor(std::span<const std::int64_t> shape,
                                               bool client_read_only = false,
                                               std::uint64_t owner_session_id = 0) {
        static_assert(DTypeOf<T>::valid, "未対応の SharedTensor 要素型です。");
        auto [tref, blob] = alloc_tensor_impl(DTypeOf<T>::value, shape, client_read_only,
                                              owner_session_id, /*add_host_pin=*/true);
        return SharedTensor<T>(std::move(tref), std::move(blob));
    }

    /**
     * @brief ゲスト RPC（`rpc.shm.alloc`）向けにテンソル記述子のみを確保します。
     * @param dtype_name 要素型名。
     * @param shape 形状。
     * @param read_only 読み取り専用フラグ。
     * @param session_id 所有セッション ID。
     * @return テンソル記述子 @ref TensorRef 。
     */
    [[nodiscard]] VIVARIUM_API TensorRef alloc_guest_tensor(std::string_view dtype_name,
                                                            std::span<const std::int64_t> shape,
                                                            bool read_only,
                                                            std::uint64_t session_id);

    /**
     * @brief 既存リースをホスト正本検証付きでピン留めします。
     * @param lease_id リース ID。
     * @return ピン留め済み @ref SharedBlob 。
     */
    [[nodiscard]] VIVARIUM_API SharedBlob pin_lease(const std::string& lease_id);

    /**
     * @brief 既存 @ref BlobRef のスライス境界とホスト正本情報を検証・正規化してピン留めします。
     * @param descriptor 入力記述子。
     * @return ピン留め済み @ref SharedBlob 。
     */
    [[nodiscard]] VIVARIUM_API SharedBlob pin_blob(const BlobRef& descriptor);

    /**
     * @brief 既存 @ref TensorRef の境界・アラインメント・`dtype`・C
     * 連続性を検証してピン留めします。
     * @tparam T 期待する要素型。
     * @param descriptor 入力テンソル記述子。
     * @return ピン留め済み @ref SharedTensor 。
     */
    template <typename T> [[nodiscard]] SharedTensor<T> pin_tensor(const TensorRef& descriptor) {
        static_assert(DTypeOf<T>::valid, "未対応の SharedTensor 要素型です。");
        auto [normalized, blob] = pin_tensor_impl(DTypeOf<T>::value, descriptor);
        return SharedTensor<T>(std::move(normalized), std::move(blob));
    }

    /**
     * @brief 指定リースの基本参照を解放します（所有権検証任意）。
     * @param lease_id 解放対象リース ID。
     * @param caller_session_id 呼び出し元セッション ID。
     * @param enforce_owner `true` の場合は所有者不一致時に拒否。
     * @return 解放した場合 `true`、既に未登録の場合 `false`。
     */
    VIVARIUM_API bool release_lease(const std::string& lease_id,
                                    std::uint64_t caller_session_id = 0,
                                    bool enforce_owner = false);

    /**
     * @brief 切断セッションが所有する全リースを解放し、遅延確保中の同セッション要求も遮断します。
     * @param session_id 切断されたセッション ID。
     */
    VIVARIUM_API void release_session_leases(std::uint64_t session_id);

    /**
     * @brief アクティブセッションを登録し、切断後の永続 ID 保持を不要にします。
     * @param session_id 接続されたセッション ID（0 は無視）。
     */
    VIVARIUM_API void register_session(std::uint64_t session_id);

    /**
     * @brief 現在の登録リース数を返します（テスト・診断用）。
     * @return 登録済みリース件数。
     */
    [[nodiscard]] VIVARIUM_API std::size_t active_lease_count() const;

    /**
     * @brief 現在の確保合計バイト数を返します（テスト・診断用）。
     * @return 合計バイト数。
     */
    [[nodiscard]] VIVARIUM_API std::int64_t total_allocated_bytes() const;

    /**
     * @brief テンソル形状と要素サイズから C 連続バイトストライドと総バイト長を計算します。
     * @param elem_size 1 要素あたりバイト数。
     * @param shape 形状配列。
     * @param out_strides 出力バイトストライド。
     * @return 総バイト長（0 要素時は 0、0 次元スカラー時は `elem_size`）。
     * @throws RpcException 負の次元または乗算オーバーフロー時。
     */
    [[nodiscard]] VIVARIUM_API static std::int64_t
    compute_contiguous_strides(std::size_t elem_size, std::span<const std::int64_t> shape,
                               std::vector<std::int64_t>& out_strides);

  private:
    /// @brief OS 固有マッピングハンドルを保持する内部エントリです。
    struct LeaseEntry;

    VIVARIUM_API std::pair<TensorRef, SharedBlob>
    alloc_tensor_impl(DType dtype, std::span<const std::int64_t> shape, bool client_read_only,
                      std::uint64_t owner_session_id, bool add_host_pin);

    VIVARIUM_API std::pair<TensorRef, SharedBlob> pin_tensor_impl(DType expected_dtype,
                                                                  const TensorRef& descriptor);

    std::shared_ptr<LeaseEntry> create_lease(std::int64_t byte_length, bool read_only,
                                             std::uint64_t owner_session_id, bool add_host_pin);

    void decrement_ref(const std::shared_ptr<LeaseEntry>& entry);
    void decrement_quota_locked(std::uint64_t owner_session_id, std::int64_t byte_length);
    void dispose_backing(LeaseEntry& entry) noexcept;

    /// @brief 1 セッションあたりの最大リース数。
    std::size_t max_leases_per_session_;
    /// @brief 1 セッションあたりの最大バイト数。
    std::int64_t max_bytes_per_session_;
    /// @brief ホスト全体の最大バイト数。
    std::int64_t max_total_bytes_;
    /// @brief POSIX 共有メモリルートディレクトリオーバーライド。
    std::string shm_dir_override_;
    /// @brief ホストインスタンス ID。
    std::string instance_id_;

    /// @brief テーブル・クォータ・切断セット保護ロック。
    mutable std::mutex mutex_;
    /// @brief 連番採番カウンタ。
    std::uint64_t next_lease_seq_ = 0;
    /// @brief 登録済みリース表。
    std::unordered_map<std::string, std::shared_ptr<LeaseEntry>> leases_;
    /// @brief セッションごとの現在リース数。
    std::unordered_map<std::uint64_t, std::size_t> session_lease_counts_;
    /// @brief セッションごとの現在確保バイト数。
    std::unordered_map<std::uint64_t, std::int64_t> session_bytes_;
    /// @brief `register_session()` による生存セッション集合追跡を有効にするかどうか。
    bool track_live_sessions_ = false;
    /// @brief 生存中のセッション集合（O(active sessions)）。
    std::unordered_set<std::uint64_t> live_sessions_;
    /// @brief Phase 2 ロック外確保中のセッション別カウンタ（完了時に削除）。
    std::unordered_map<std::uint64_t, std::size_t> inflight_allocs_;
    /// @brief 確保中に切断要求を受けたセッション集合（確保完了時に削除）。
    std::unordered_set<std::uint64_t> closing_inflight_sessions_;
    /// @brief 全体合計バイト数。
    std::int64_t total_bytes_ = 0;
    /// @brief 破棄済みフラグ。
    bool disposed_ = false;
};

} // namespace vivarium
