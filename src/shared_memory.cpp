/**
 * @file shared_memory.cpp
 * @brief 1 リース = 1 OS マッピングの 3 フェーズ原子的共有メモリマネージャー実装です。
 */
#include "vivarium/shared_memory.hpp"

#include "internal/sha256.hpp"
#include "internal/transport.hpp"

#include <algorithm>
#include <bit>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <utility>

#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace vivarium {

namespace {

#ifdef _WIN32
std::wstring utf8_to_wide(std::string_view s) {
    if (s.empty()) {
        return {};
    }
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) {
        return {};
    }
    std::wstring out(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}
#endif

#ifndef _WIN32
std::string resolve_posix_shm_dir(const std::string& override_dir, const std::string& instance_id) {
    std::string root = override_dir;
    if (root.empty()) {
        if (const char* xdg = std::getenv("XDG_RUNTIME_DIR"); xdg != nullptr && *xdg != '\0') {
            root = xdg;
        } else {
            struct stat st{};
            if (::stat("/dev/shm", &st) == 0 && S_ISDIR(st.st_mode)) {
                root = "/dev/shm";
            } else if (const char* tmp = std::getenv("TMPDIR"); tmp != nullptr && *tmp != '\0') {
                root = tmp;
            } else {
                root = "/tmp";
            }
        }
    }
    const std::string user_bucket = "v-" + std::to_string(static_cast<unsigned long>(::geteuid()));
    return internal::ensure_private_subtree(root, {user_bucket, "shm", instance_id});
}
#endif

std::int64_t checked_mul(std::int64_t a, std::int64_t b) {
    if (a < 0 || b < 0) {
        throw RpcException(ErrorCode::SharedMemoryError, "負のテンソル次元は指定できません。");
    }
    if (a == 0 || b == 0) {
        return 0;
    }
    if (a > std::numeric_limits<std::int64_t>::max() / b) {
        throw RpcException(ErrorCode::SharedMemoryError,
                           "テンソルバイト長がオーバーフローしました。");
    }
    return a * b;
}

} // namespace

Float16 Float16::from_float(float value) noexcept {
    // IEEE 754 binary32 -> binary16 (round-to-nearest-even)
    const std::uint32_t f = std::bit_cast<std::uint32_t>(value);
    const std::uint16_t sign = static_cast<std::uint16_t>((f >> 16u) & 0x8000u);
    const std::int32_t exp = static_cast<std::int32_t>((f >> 23u) & 0xffu) - 127 + 15;
    std::uint32_t mant = f & 0x007fffffu;
    if (((f >> 23u) & 0xffu) == 0xffu) {
        if (mant != 0) {
            return Float16{static_cast<std::uint16_t>(sign | 0x7e00u)};
        }
        return Float16{static_cast<std::uint16_t>(sign | 0x7c00u)};
    }
    if (exp >= 31) {
        return Float16{static_cast<std::uint16_t>(sign | 0x7c00u)};
    }
    if (exp <= 0) {
        if (exp < -10) {
            return Float16{sign};
        }
        mant |= 0x00800000u;
        const std::uint32_t shift = static_cast<std::uint32_t>(14 - exp);
        const std::uint32_t half_mant = mant >> shift;
        const std::uint32_t rem = mant & ((1u << shift) - 1u);
        const std::uint32_t halfway = 1u << (shift - 1u);
        const std::uint32_t inc =
            (rem > halfway || (rem == halfway && (half_mant & 1u) != 0u)) ? 1u : 0u;
        return Float16{static_cast<std::uint16_t>(sign | (half_mant + inc))};
    }
    const std::uint32_t rem = mant & 0x1fffu;
    std::uint32_t half_mant = mant >> 13u;
    std::uint32_t out_exp = static_cast<std::uint32_t>(exp);
    if (rem > 0x1000u || (rem == 0x1000u && (half_mant & 1u) != 0u)) {
        ++half_mant;
        if (half_mant >= 0x0400u) {
            half_mant = 0;
            ++out_exp;
            if (out_exp >= 31u) {
                return Float16{static_cast<std::uint16_t>(sign | 0x7c00u)};
            }
        }
    }
    return Float16{static_cast<std::uint16_t>(sign | (out_exp << 10u) | half_mant)};
}

float Float16::to_float() const noexcept {
    const std::uint32_t sign = static_cast<std::uint32_t>(bits & 0x8000u) << 16u;
    std::uint32_t exp = (bits >> 10u) & 0x1fu;
    std::uint32_t mant = bits & 0x03ffu;
    if (exp == 0x1fu) {
        return std::bit_cast<float>(sign | 0x7f800000u | (mant != 0u ? 0x00400000u : 0u));
    }
    if (exp == 0u) {
        if (mant == 0u) {
            return std::bit_cast<float>(sign);
        }
        exp = 127u - 14u;
        while ((mant & 0x0400u) == 0u) {
            mant <<= 1u;
            --exp;
        }
        mant &= 0x03ffu;
        return std::bit_cast<float>(sign | (exp << 23u) | (mant << 13u));
    }
    exp += (127u - 15u);
    return std::bit_cast<float>(sign | (exp << 23u) | (mant << 13u));
}

BFloat16 BFloat16::from_float(float value) noexcept {
    const std::uint32_t f = std::bit_cast<std::uint32_t>(value);
    if ((f & 0x7f800000u) == 0x7f800000u && (f & 0x007fffffu) != 0u) {
        return BFloat16{static_cast<std::uint16_t>((f >> 16u) | 0x0040u)};
    }
    const std::uint32_t rounding_bias = ((f >> 16u) & 1u) + 0x7fffu;
    return BFloat16{static_cast<std::uint16_t>((f + rounding_bias) >> 16u)};
}

float BFloat16::to_float() const noexcept {
    return std::bit_cast<float>(static_cast<std::uint32_t>(bits) << 16u);
}

std::string_view dtype_wire_name(DType dtype) noexcept {
    switch (dtype) {
    case DType::F16:
        return "f16";
    case DType::BF16:
        return "bf16";
    case DType::F32:
        return "f32";
    case DType::F64:
        return "f64";
    case DType::I8:
        return "i8";
    case DType::U8:
        return "u8";
    case DType::I16:
        return "i16";
    case DType::U16:
        return "u16";
    case DType::I32:
        return "i32";
    case DType::U32:
        return "u32";
    case DType::I64:
        return "i64";
    case DType::U64:
        return "u64";
    case DType::Bool:
        return "bool";
    }
    return "f32";
}

DType parse_dtype(std::string_view name) {
    if (name == "f16")
        return DType::F16;
    if (name == "bf16")
        return DType::BF16;
    if (name == "f32")
        return DType::F32;
    if (name == "f64")
        return DType::F64;
    if (name == "i8")
        return DType::I8;
    if (name == "u8")
        return DType::U8;
    if (name == "i16")
        return DType::I16;
    if (name == "u16")
        return DType::U16;
    if (name == "i32")
        return DType::I32;
    if (name == "u32")
        return DType::U32;
    if (name == "i64")
        return DType::I64;
    if (name == "u64")
        return DType::U64;
    if (name == "bool")
        return DType::Bool;
    throw RpcException(ErrorCode::SharedMemoryError,
                       "未知のテンソル dtype です: '" + std::string(name) + "'。");
}

std::size_t dtype_byte_size(DType dtype) noexcept {
    switch (dtype) {
    case DType::I8:
    case DType::U8:
    case DType::Bool:
        return 1;
    case DType::F16:
    case DType::BF16:
    case DType::I16:
    case DType::U16:
        return 2;
    case DType::F32:
    case DType::I32:
    case DType::U32:
        return 4;
    case DType::F64:
    case DType::I64:
    case DType::U64:
        return 8;
    }
    return 4;
}

nlohmann::json SchemaTraits<BlobRef>::to_json(const BlobRef& ref) {
    return {
        {"leaseId", ref.lease_id},           {"mapKind", ref.map_kind},
        {"mapPath", ref.map_path},           {"offsetBytes", ref.offset_bytes},
        {"byteLength", ref.byte_length},     {"readOnly", ref.read_only},
        {"sessionOwned", ref.session_owned},
    };
}

BlobRef SchemaTraits<BlobRef>::from_json(const nlohmann::json& j, std::string_view path) {
    if (!j.is_object()) {
        throw RpcException(ErrorCode::InvalidParams,
                           std::string(path) + ": BlobRef オブジェクトが必要です。");
    }
    BlobRef ref;
    if (!j.contains("leaseId") || !j["leaseId"].is_string()) {
        throw RpcException(ErrorCode::InvalidParams, std::string(path) + ".leaseId が必要です。");
    }
    ref.lease_id = j["leaseId"].get<std::string>();
    if (j.contains("mapKind") && j["mapKind"].is_string())
        ref.map_kind = j["mapKind"].get<std::string>();
    if (j.contains("mapPath") && j["mapPath"].is_string())
        ref.map_path = j["mapPath"].get<std::string>();
    if (j.contains("offsetBytes") && j["offsetBytes"].is_number_integer()) {
        ref.offset_bytes = j["offsetBytes"].get<std::int64_t>();
    }
    if (j.contains("byteLength") && j["byteLength"].is_number_integer()) {
        ref.byte_length = j["byteLength"].get<std::int64_t>();
    }
    if (j.contains("readOnly") && j["readOnly"].is_boolean())
        ref.read_only = j["readOnly"].get<bool>();
    if (j.contains("sessionOwned") && j["sessionOwned"].is_boolean()) {
        ref.session_owned = j["sessionOwned"].get<bool>();
    }
    return ref;
}

nlohmann::json SchemaTraits<TensorRef>::to_json(const TensorRef& ref) {
    return {
        {"blob", SchemaTraits<BlobRef>::to_json(ref.blob)},
        {"dtype", ref.dtype},
        {"shape", ref.shape},
        {"byteStrides", ref.byte_strides},
    };
}

TensorRef SchemaTraits<TensorRef>::from_json(const nlohmann::json& j, std::string_view path) {
    if (!j.is_object() || !j.contains("blob") || !j.contains("dtype") || !j.contains("shape")) {
        throw RpcException(ErrorCode::InvalidParams,
                           std::string(path) + ": TensorRef 必須フィールドが欠落しています。");
    }
    TensorRef ref;
    ref.blob = SchemaTraits<BlobRef>::from_json(j["blob"], std::string(path) + ".blob");
    if (!j["dtype"].is_string() || !j["shape"].is_array()) {
        throw RpcException(ErrorCode::InvalidParams,
                           std::string(path) + ": dtype/shape の型が不正です。");
    }
    ref.dtype = j["dtype"].get<std::string>();
    for (const auto& d : j["shape"]) {
        if (!d.is_number_integer()) {
            throw RpcException(ErrorCode::InvalidParams,
                               std::string(path) + ".shape には整数が必要です。");
        }
        ref.shape.push_back(d.get<std::int64_t>());
    }
    if (j.contains("byteStrides") && j["byteStrides"].is_array()) {
        for (const auto& s : j["byteStrides"]) {
            if (!s.is_number_integer()) {
                throw RpcException(ErrorCode::InvalidParams,
                                   std::string(path) + ".byteStrides には整数が必要です。");
            }
            ref.byte_strides.push_back(s.get<std::int64_t>());
        }
    }
    return ref;
}

SharedBlob::SharedBlob(BlobRef descriptor, std::byte* base_ptr, std::function<void()> release_fn)
    : descriptor_(std::move(descriptor)), data_ptr_(base_ptr), release_fn_(std::move(release_fn)),
      valid_(true) {
}

SharedBlob::SharedBlob(SharedBlob&& other) noexcept
    : descriptor_(std::move(other.descriptor_)), data_ptr_(std::exchange(other.data_ptr_, nullptr)),
      release_fn_(std::move(other.release_fn_)), valid_(std::exchange(other.valid_, false)) {
}

SharedBlob& SharedBlob::operator=(SharedBlob&& other) noexcept {
    if (this != &other) {
        close();
        descriptor_ = std::move(other.descriptor_);
        data_ptr_ = std::exchange(other.data_ptr_, nullptr);
        release_fn_ = std::move(other.release_fn_);
        valid_ = std::exchange(other.valid_, false);
    }
    return *this;
}

SharedBlob::~SharedBlob() {
    close();
}

std::span<std::byte> SharedBlob::span() {
    if (!valid_) {
        throw RpcException(ErrorCode::SharedMemoryError,
                           "破棄済みの SharedBlob にはアクセスできません。");
    }
    if (descriptor_.byte_length == 0) {
        return {};
    }
    if (descriptor_.read_only) {
        throw RpcException(ErrorCode::SharedMemoryError,
                           "読み取り専用 SharedBlob への書き込みビューは取得できません。");
    }
    return {data_ptr_, static_cast<std::size_t>(descriptor_.byte_length)};
}

std::span<const std::byte> SharedBlob::read_only_span() const {
    if (!valid_) {
        throw RpcException(ErrorCode::SharedMemoryError,
                           "破棄済みの SharedBlob にはアクセスできません。");
    }
    if (descriptor_.byte_length == 0) {
        return {};
    }
    return {data_ptr_, static_cast<std::size_t>(descriptor_.byte_length)};
}

void SharedBlob::flush() const {
    if (!valid_ || data_ptr_ == nullptr || descriptor_.byte_length == 0 || descriptor_.read_only) {
        return;
    }
#ifdef _WIN32
    FlushViewOfFile(data_ptr_, static_cast<SIZE_T>(descriptor_.byte_length));
#else
    ::msync(data_ptr_, static_cast<std::size_t>(descriptor_.byte_length), MS_SYNC);
#endif
}

void SharedBlob::close() noexcept {
    if (!valid_) {
        return;
    }
    valid_ = false;
    data_ptr_ = nullptr;
    if (release_fn_) {
        auto fn = std::move(release_fn_);
        release_fn_ = nullptr;
        try {
            fn();
        } catch (...) {
        }
    }
}

struct SharedMemoryManager::LeaseEntry {
    BlobRef descriptor;
    std::uint64_t owner_session_id = 0;
    std::atomic<std::int64_t> ref_count{0};
    bool base_released = false;
    std::atomic<bool> backing_disposed{false};
    std::byte* base_ptr = nullptr;
#ifdef _WIN32
    HANDLE mapping = nullptr;
#else
    int fd = -1;
#endif
};

SharedMemoryManager::SharedMemoryManager(std::size_t max_leases_per_session,
                                         std::int64_t max_bytes_per_session,
                                         std::int64_t max_total_bytes, std::string shm_dir,
                                         std::string instance_id)
    : max_leases_per_session_(max_leases_per_session),
      max_bytes_per_session_(max_bytes_per_session), max_total_bytes_(max_total_bytes),
      shm_dir_override_(std::move(shm_dir)), instance_id_(std::move(instance_id)) {
}

SharedMemoryManager::~SharedMemoryManager() {
    std::vector<std::shared_ptr<LeaseEntry>> remaining;
    {
        std::lock_guard lock(mutex_);
        disposed_ = true;
        remaining.reserve(leases_.size());
        for (auto& [_, entry] : leases_) {
            remaining.push_back(std::move(entry));
        }
        leases_.clear();
        session_lease_counts_.clear();
        session_bytes_.clear();
        total_bytes_ = 0;
    }
    for (auto& entry : remaining) {
        dispose_backing(*entry);
    }
}

std::int64_t
SharedMemoryManager::compute_contiguous_strides(std::size_t elem_size,
                                                std::span<const std::int64_t> shape,
                                                std::vector<std::int64_t>& out_strides) {
    out_strides.assign(shape.size(), 0);
    if (shape.empty()) {
        // 0 次元スカラーテンソルは 1 要素分の領域を持つ。
        return static_cast<std::int64_t>(elem_size);
    }
    std::int64_t elem_count = 1;
    for (std::int64_t dim : shape) {
        if (dim < 0) {
            throw RpcException(ErrorCode::SharedMemoryError, "負のテンソル次元は指定できません。");
        }
        elem_count = checked_mul(elem_count, dim);
    }
    if (elem_count == 0) {
        // 要素数 0 のテンソルは 0 バイト仮想リースとして安全に扱う。
        return 0;
    }
    std::int64_t stride = static_cast<std::int64_t>(elem_size);
    for (std::size_t i = shape.size(); i-- > 0;) {
        out_strides[i] = stride;
        stride = checked_mul(stride, shape[i]);
    }
    return stride;
}

std::shared_ptr<SharedMemoryManager::LeaseEntry>
SharedMemoryManager::create_lease(std::int64_t byte_length, bool read_only,
                                  std::uint64_t owner_session_id, bool add_host_pin) {
    if (byte_length < 0) {
        throw RpcException(ErrorCode::SharedMemoryError,
                           "共有メモリサイズは 0 以上である必要があります。");
    }

    // Phase 1: ロック内でクォータ予約とリース ID 採番のみ行う（OS ファイル I/O はロック外）。
    std::string lease_id;
    {
        std::lock_guard lock(mutex_);
        if (disposed_) {
            throw RpcException(ErrorCode::SharedMemoryError,
                               "共有メモリマネージャーは破棄済みです。");
        }
        if (owner_session_id != 0 && track_live_sessions_ &&
            !live_sessions_.contains(owner_session_id)) {
            throw RpcException(ErrorCode::SharedMemoryError,
                               "未登録または切断済みセッションの共有メモリ確保です。");
        }
        const std::size_t cur_count = session_lease_counts_[owner_session_id];
        if (owner_session_id != 0 && max_leases_per_session_ > 0 &&
            cur_count >= max_leases_per_session_) {
            throw RpcException(ErrorCode::SharedMemoryError,
                               "セッションあたりの共有メモリリース数上限を超過しました。");
        }
        const std::int64_t cur_bytes = session_bytes_[owner_session_id];
        constexpr std::int64_t kMaxI64 = std::numeric_limits<std::int64_t>::max();
        if (byte_length > kMaxI64 - cur_bytes || byte_length > kMaxI64 - total_bytes_) {
            throw RpcException(ErrorCode::SharedMemoryError,
                               "共有メモリバイト数が 64-bit 上限を超過しました。");
        }
        if (owner_session_id != 0 && max_bytes_per_session_ > 0 &&
            byte_length > max_bytes_per_session_ - cur_bytes) {
            throw RpcException(ErrorCode::SharedMemoryError,
                               "セッションあたりの共有メモリバイト上限を超過しました。");
        }
        if (max_total_bytes_ > 0 && byte_length > max_total_bytes_ - total_bytes_) {
            throw RpcException(ErrorCode::SharedMemoryError,
                               "ホスト全体の共有メモリバイト上限を超過しました。");
        }
        session_lease_counts_[owner_session_id] = cur_count + 1;
        session_bytes_[owner_session_id] = cur_bytes + byte_length;
        total_bytes_ += byte_length;
        if (owner_session_id != 0) {
            ++inflight_allocs_[owner_session_id];
        }
        lease_id = "lease-" + std::to_string(++next_lease_seq_) + "-" + internal::random_hex(4);
    }

    // Phase 2: ロック外で 1 リース = 1 OS マッピングを作成（0 バイトは仮想エントリ）。
    auto entry = std::make_shared<LeaseEntry>();
    entry->owner_session_id = owner_session_id;
    entry->descriptor.lease_id = lease_id;
    entry->descriptor.offset_bytes = 0;
    entry->descriptor.byte_length = byte_length;
    entry->descriptor.read_only = read_only;
    entry->descriptor.session_owned = (owner_session_id != 0);

    try {
        if (byte_length == 0) {
#ifdef _WIN32
            entry->descriptor.map_kind = "win_named";
            entry->descriptor.map_path = "Local\\vivarium-empty-" + lease_id;
#else
            entry->descriptor.map_kind = "file";
            entry->descriptor.map_path = "";
#endif
        } else {
#ifdef _WIN32
            const std::string name = "Local\\vivarium-" + internal::random_hex(12);
            const std::wstring wname = utf8_to_wide(name);
            const auto high = static_cast<DWORD>(static_cast<std::uint64_t>(byte_length) >> 32u);
            const auto low =
                static_cast<DWORD>(static_cast<std::uint64_t>(byte_length) & 0xffffffffu);
            HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, high,
                                                low, wname.c_str());
            if (mapping == nullptr) {
                throw RpcException(ErrorCode::SharedMemoryError,
                                   "Windows 共有メモリ作成に失敗しました。");
            }
            void* ptr =
                MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, static_cast<SIZE_T>(byte_length));
            if (ptr == nullptr) {
                CloseHandle(mapping);
                throw RpcException(ErrorCode::SharedMemoryError,
                                   "Windows 共有メモリマッピングに失敗しました。");
            }
            entry->mapping = mapping;
            entry->base_ptr = static_cast<std::byte*>(ptr);
            entry->descriptor.map_kind = "win_named";
            entry->descriptor.map_path = name;
#else
            const std::string dir = resolve_posix_shm_dir(shm_dir_override_, instance_id_);
            const std::string path = dir + "/" + lease_id + ".shm";
            int open_flags = O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW;
#ifdef O_CLOEXEC
            open_flags |= O_CLOEXEC;
#endif
            const int fd = ::open(path.c_str(), open_flags, 0600);
            if (fd < 0) {
                throw RpcException(ErrorCode::SharedMemoryError,
                                   "POSIX 共有メモリファイル作成に失敗しました: " + path);
            }
            if (::ftruncate(fd, static_cast<off_t>(byte_length)) != 0) {
                ::close(fd);
                ::unlink(path.c_str());
                throw RpcException(ErrorCode::SharedMemoryError,
                                   "POSIX 共有メモリサイズ設定に失敗しました。");
            }
            void* ptr = ::mmap(nullptr, static_cast<std::size_t>(byte_length),
                               PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (ptr == MAP_FAILED) {
                ::close(fd);
                ::unlink(path.c_str());
                throw RpcException(ErrorCode::SharedMemoryError, "POSIX mmap に失敗しました。");
            }
            entry->fd = fd;
            entry->base_ptr = static_cast<std::byte*>(ptr);
            entry->descriptor.map_kind = "file";
            entry->descriptor.map_path = path;
#endif
        }
    } catch (...) {
        std::lock_guard lock(mutex_);
        if (owner_session_id != 0) {
            if (auto iit = inflight_allocs_.find(owner_session_id); iit != inflight_allocs_.end()) {
                if (iit->second <= 1) {
                    inflight_allocs_.erase(iit);
                    closing_inflight_sessions_.erase(owner_session_id);
                } else {
                    --iit->second;
                }
            }
        }
        decrement_quota_locked(owner_session_id, byte_length);
        throw;
    }

    // Phase 3: ロックを再取得して切断再検査し、初期 ref_count を原子的に確定（P0 UAF 対策）。
    bool rejected = false;
    {
        std::lock_guard lock(mutex_);
        bool session_dead = false;
        if (owner_session_id != 0) {
            if (track_live_sessions_ && !live_sessions_.contains(owner_session_id)) {
                session_dead = true;
            }
            if (closing_inflight_sessions_.contains(owner_session_id)) {
                session_dead = true;
            }
            if (auto iit = inflight_allocs_.find(owner_session_id); iit != inflight_allocs_.end()) {
                if (iit->second <= 1) {
                    inflight_allocs_.erase(iit);
                    closing_inflight_sessions_.erase(owner_session_id);
                } else {
                    --iit->second;
                }
            }
        }
        if (disposed_ || session_dead) {
            decrement_quota_locked(owner_session_id, byte_length);
            rejected = true;
        } else {
            entry->ref_count.store(add_host_pin ? 2 : 1, std::memory_order_relaxed);
            leases_.emplace(lease_id, entry);
        }
    }
    if (rejected) {
        dispose_backing(*entry);
        throw RpcException(ErrorCode::SharedMemoryError,
                           "確保中にセッションが切断されたかホストが停止しました。");
    }
    return entry;
}

SharedBlob SharedMemoryManager::alloc_blob(std::int64_t byte_length, bool client_read_only,
                                           std::uint64_t owner_session_id) {
    auto entry =
        create_lease(byte_length, client_read_only, owner_session_id, /*add_host_pin=*/true);
    BlobRef host_desc = entry->descriptor;
    // ホスト自身は書き込み初期化できるよう read_only=false のままビューを返す。
    host_desc.read_only = false;
    return SharedBlob(std::move(host_desc), entry->base_ptr,
                      [this, entry]() { decrement_ref(entry); });
}

BlobRef SharedMemoryManager::alloc_guest_blob(std::int64_t byte_length, bool read_only,
                                              std::uint64_t session_id) {
    return create_lease(byte_length, read_only, session_id, /*add_host_pin=*/false)->descriptor;
}

std::pair<TensorRef, SharedBlob>
SharedMemoryManager::alloc_tensor_impl(DType dtype, std::span<const std::int64_t> shape,
                                       bool client_read_only, std::uint64_t owner_session_id,
                                       bool add_host_pin) {
    std::vector<std::int64_t> strides;
    const std::int64_t total_bytes =
        compute_contiguous_strides(dtype_byte_size(dtype), shape, strides);
    auto entry = create_lease(total_bytes, client_read_only, owner_session_id, add_host_pin);

    TensorRef tref;
    tref.blob = entry->descriptor;
    tref.dtype = std::string(dtype_wire_name(dtype));
    tref.shape.assign(shape.begin(), shape.end());
    tref.byte_strides = std::move(strides);

    if (!add_host_pin) {
        return {std::move(tref), SharedBlob{}};
    }
    BlobRef host_desc = entry->descriptor;
    host_desc.read_only = false;
    return {std::move(tref), SharedBlob(std::move(host_desc), entry->base_ptr,
                                        [this, entry]() { decrement_ref(entry); })};
}

TensorRef SharedMemoryManager::alloc_guest_tensor(std::string_view dtype_name,
                                                  std::span<const std::int64_t> shape,
                                                  bool read_only, std::uint64_t session_id) {
    const DType dtype = parse_dtype(dtype_name);
    auto [tref, _] = alloc_tensor_impl(dtype, shape, read_only, session_id, /*add_host_pin=*/false);
    return tref;
}

SharedBlob SharedMemoryManager::pin_lease(const std::string& lease_id) {
    std::shared_ptr<LeaseEntry> entry;
    {
        std::lock_guard lock(mutex_);
        auto it = leases_.find(lease_id);
        if (it == leases_.end() || it->second->backing_disposed.load()) {
            throw RpcException(ErrorCode::SharedMemoryError,
                               "共有メモリリースが見つからないか既に解放済みです: '" + lease_id +
                                   "'");
        }
        entry = it->second;
        entry->ref_count.fetch_add(1, std::memory_order_acq_rel);
    }
    return SharedBlob(entry->descriptor, entry->base_ptr,
                      [this, entry]() { decrement_ref(entry); });
}

SharedBlob SharedMemoryManager::pin_blob(const BlobRef& descriptor) {
    if (descriptor.offset_bytes < 0 || descriptor.byte_length < 0) {
        throw RpcException(ErrorCode::SharedMemoryError,
                           "負のオフセットまたはサイズは許可されていません。");
    }
    std::shared_ptr<LeaseEntry> entry;
    {
        std::lock_guard lock(mutex_);
        auto it = leases_.find(descriptor.lease_id);
        if (it == leases_.end() || it->second->backing_disposed.load()) {
            throw RpcException(ErrorCode::SharedMemoryError,
                               "共有メモリリースが見つかりません: '" + descriptor.lease_id + "'");
        }
        entry = it->second;
        if (descriptor.offset_bytes > entry->descriptor.byte_length ||
            descriptor.byte_length > entry->descriptor.byte_length - descriptor.offset_bytes) {
            throw RpcException(ErrorCode::SharedMemoryError,
                               "BlobRef スライスがリースの境界を超えています。");
        }
        entry->ref_count.fetch_add(1, std::memory_order_acq_rel);
    }
    // ゲスト送信の map_path / map_kind を信用せずホスト正本へ正規化し、read_only の格下げも防ぐ。
    BlobRef normalized = entry->descriptor;
    normalized.offset_bytes = descriptor.offset_bytes;
    normalized.byte_length = descriptor.byte_length;
    normalized.read_only = entry->descriptor.read_only || descriptor.read_only;
    std::byte* slice_ptr =
        entry->base_ptr == nullptr ? nullptr : (entry->base_ptr + descriptor.offset_bytes);
    return SharedBlob(std::move(normalized), slice_ptr, [this, entry]() { decrement_ref(entry); });
}

std::pair<TensorRef, SharedBlob> SharedMemoryManager::pin_tensor_impl(DType expected_dtype,
                                                                      const TensorRef& descriptor) {
    const DType actual_dtype = parse_dtype(descriptor.dtype);
    if (actual_dtype != expected_dtype) {
        throw RpcException(ErrorCode::SharedMemoryError, "テンソルの dtype が一致しません。");
    }
    const std::size_t elem_size = dtype_byte_size(expected_dtype);
    if (elem_size > 1 &&
        (descriptor.blob.offset_bytes % static_cast<std::int64_t>(elem_size)) != 0) {
        throw RpcException(ErrorCode::SharedMemoryError,
                           "テンソルのオフセットが要素型のアラインメントに一致しません。");
    }
    std::vector<std::int64_t> expected_strides;
    const std::int64_t required_bytes =
        compute_contiguous_strides(elem_size, descriptor.shape, expected_strides);
    if (descriptor.blob.byte_length < required_bytes) {
        throw RpcException(ErrorCode::SharedMemoryError,
                           "テンソル領域のバイト長が形状に対して不足しています。");
    }
    if (!descriptor.byte_strides.empty() && descriptor.byte_strides != expected_strides) {
        throw RpcException(
            ErrorCode::SharedMemoryError,
            "C++ 側では C 連続 (row-major) レイアウトのテンソルのみサポートしています。");
    }
    SharedBlob blob = pin_blob(descriptor.blob);
    TensorRef normalized = descriptor;
    normalized.blob = blob.descriptor();
    normalized.byte_strides = std::move(expected_strides);
    return {std::move(normalized), std::move(blob)};
}

bool SharedMemoryManager::release_lease(const std::string& lease_id,
                                        std::uint64_t caller_session_id, bool enforce_owner) {
    std::shared_ptr<LeaseEntry> entry;
    {
        std::lock_guard lock(mutex_);
        auto it = leases_.find(lease_id);
        if (it == leases_.end()) {
            return false;
        }
        entry = it->second;
        if (enforce_owner && entry->owner_session_id != caller_session_id) {
            throw RpcException(ErrorCode::SharedMemoryError,
                               "他セッション所有の共有メモリリースは解放できません。");
        }
        if (entry->base_released) {
            return false;
        }
        entry->base_released = true;
        leases_.erase(it);
        decrement_quota_locked(entry->owner_session_id, entry->descriptor.byte_length);
    }
    decrement_ref(entry);
    return true;
}

void SharedMemoryManager::register_session(std::uint64_t session_id) {
    if (session_id == 0) {
        return;
    }
    std::lock_guard lock(mutex_);
    track_live_sessions_ = true;
    live_sessions_.insert(session_id);
}

void SharedMemoryManager::release_session_leases(std::uint64_t session_id) {
    if (session_id == 0) {
        return;
    }
    std::vector<std::shared_ptr<LeaseEntry>> to_release;
    {
        std::lock_guard lock(mutex_);
        if (track_live_sessions_) {
            live_sessions_.erase(session_id);
        }
        // Phase 2 進行中の確保のみ切断マークを付け、完了時に自動掃除されるようにする。
        if (inflight_allocs_.contains(session_id)) {
            closing_inflight_sessions_.insert(session_id);
        }
        for (auto it = leases_.begin(); it != leases_.end();) {
            if (it->second->owner_session_id == session_id) {
                it->second->base_released = true;
                decrement_quota_locked(session_id, it->second->descriptor.byte_length);
                to_release.push_back(std::move(it->second));
                it = leases_.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (const auto& entry : to_release) {
        decrement_ref(entry);
    }
}

std::size_t SharedMemoryManager::active_lease_count() const {
    std::lock_guard lock(mutex_);
    return leases_.size();
}

std::int64_t SharedMemoryManager::total_allocated_bytes() const {
    std::lock_guard lock(mutex_);
    return total_bytes_;
}

void SharedMemoryManager::decrement_ref(const std::shared_ptr<LeaseEntry>& entry) {
    if (entry->ref_count.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        dispose_backing(*entry);
    }
}

void SharedMemoryManager::decrement_quota_locked(std::uint64_t owner_session_id,
                                                 std::int64_t byte_length) {
    if (auto cit = session_lease_counts_.find(owner_session_id);
        cit != session_lease_counts_.end()) {
        if (cit->second <= 1)
            session_lease_counts_.erase(cit);
        else
            --cit->second;
    }
    if (auto bit = session_bytes_.find(owner_session_id); bit != session_bytes_.end()) {
        bit->second = std::max<std::int64_t>(0, bit->second - byte_length);
        if (bit->second == 0)
            session_bytes_.erase(bit);
    }
    total_bytes_ = std::max<std::int64_t>(0, total_bytes_ - byte_length);
}

void SharedMemoryManager::dispose_backing(LeaseEntry& entry) noexcept {
    if (entry.backing_disposed.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
#ifdef _WIN32
    if (entry.base_ptr != nullptr) {
        UnmapViewOfFile(entry.base_ptr);
        entry.base_ptr = nullptr;
    }
    if (entry.mapping != nullptr) {
        CloseHandle(entry.mapping);
        entry.mapping = nullptr;
    }
#else
    if (entry.base_ptr != nullptr && entry.descriptor.byte_length > 0) {
        ::munmap(entry.base_ptr, static_cast<std::size_t>(entry.descriptor.byte_length));
        entry.base_ptr = nullptr;
    }
    if (entry.fd >= 0) {
        ::close(entry.fd);
        entry.fd = -1;
    }
    if (!entry.descriptor.map_path.empty() && entry.descriptor.map_kind == "file") {
        ::unlink(entry.descriptor.map_path.c_str());
    }
#endif
}

} // namespace vivarium
