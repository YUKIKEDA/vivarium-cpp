/**
 * @file transport.hpp
 * @brief Windows Named Pipe / POSIX AF_UNIX 共通の内部トランスポート抽象です。
 */
#pragma once

#include "vivarium/export.hpp"

#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace vivarium::internal {

/**
 * @brief 接続済み 1 セッション分の全二重バイトストリーム抽象です。
 */
class IpcConnection {
  public:
    virtual ~IpcConnection() = default;

    /**
     * @brief 最大 `max_bytes` バイトを受信します。
     * @param dst 書き込み先バッファ。
     * @param max_bytes 最大読取バイト数。
     * @return 実際に読み込んだバイト数（EOF / 切断時は 0）。
     */
    virtual std::size_t read_some(char* dst, std::size_t max_bytes) = 0;

    /**
     * @brief 指定バッファを全量送信します。
     * @param src 送信先頭ポインタ。
     * @param len 送信バイト数。
     * @return 成功時 `true`、切断・失敗時 `false`。
     */
    virtual bool write_all(const char* src, std::size_t len) = 0;

    /**
     * @brief 接続を即時閉鎖し、待機中の read/write を解除します（冪等）。
     */
    virtual void close() noexcept = 0;
};

/**
 * @brief OS 固有 IPC リスナー抽象（Windows Named Pipe / POSIX AF_UNIX）。
 */
class IpcListener {
  public:
    virtual ~IpcListener() = default;

    /**
     * @brief 公開エンドポイント文字列を取得します。
     * @return Named Pipe パスまたはソケットパス。
     */
    [[nodiscard]] virtual const std::string& endpoint() const noexcept = 0;

    /**
     * @brief 次のクライアント接続を受け入れます。
     * @return 接続オブジェクト（閉鎖時は `nullptr`）。
     */
    virtual std::unique_ptr<IpcConnection> accept() = 0;

    /**
     * @brief リスナーを閉じ、待機中の accept を解除します（冪等）。
     */
    virtual void close() noexcept = 0;
};

/**
 * @brief 現在の OS 向けのセキュアな IPC リスナーを作成します。
 * @param package_name 自動パス生成に使うパッケージ名。
 * @param custom_endpoint 任意の明示パス（空時は自動生成）。
 * @param xdg_runtime_dir_override POSIX ソケット配置ルートオーバーライド。
 * @return 初期化済み @ref IpcListener 。
 */
[[nodiscard]] VIVARIUM_API std::unique_ptr<IpcListener>
create_ipc_listener(const std::string& package_name, const std::string& custom_endpoint,
                    const std::string& xdg_runtime_dir_override);

/**
 * @brief 指定パスに symlink が含まれないこと・所有者検証付きで `0700`
 * 管理サブディレクトリを作成します（POSIX）。
 * @param base_dir 呼び出し元指定ルート（ルート自体は `chmod` しない）。
 * @param subdirs 配下に作成する相対セグメント一覧（`.` / `..` / `/` を拒否）。
 * @return 作成されたサブディレクトリ絶対パス。
 */
[[nodiscard]] VIVARIUM_API std::string
ensure_private_subtree(const std::string& base_dir, const std::vector<std::string>& subdirs);

/**
 * @brief ファイルまたはディレクトリが symlink でないことを検証します（壊れた symlink も拒否）。
 * @param path 検査対象パス。
 */
VIVARIUM_API void reject_symlink(const std::string& path);

} // namespace vivarium::internal
