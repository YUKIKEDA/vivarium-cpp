/**
 * @file export.hpp
 * @brief 静的／共有ライブラリ（`BUILD_SHARED_LIBS=ON`）双方でシンボル可視性を制御するマクロです。
 */
#pragma once

/**
 * @def VIVARIUM_API
 * @brief 共有ライブラリ構築時に公開／内部テスト対象シンボルをエクスポート／インポートします。
 *
 * 静的ライブラリ構築時（既定）は何も展開しません。
 */
/**
 * @def VIVARIUM_EXCEPTION_API
 * @brief POSIX 共有ライブラリ（`-fvisibility=hidden`）で例外クラスの typeinfo を公開します。
 */
#if defined(VIVARIUM_SHARED_BUILD)
#if defined(_WIN32)
#if defined(VIVARIUM_EXPORTS)
#define VIVARIUM_API __declspec(dllexport)
#else
#define VIVARIUM_API __declspec(dllimport)
#endif
#define VIVARIUM_EXCEPTION_API
#elif defined(__GNUC__) || defined(__clang__)
#define VIVARIUM_API __attribute__((visibility("default")))
#define VIVARIUM_EXCEPTION_API __attribute__((visibility("default")))
#else
#define VIVARIUM_API
#define VIVARIUM_EXCEPTION_API
#endif
#else
#define VIVARIUM_API
#define VIVARIUM_EXCEPTION_API
#endif
