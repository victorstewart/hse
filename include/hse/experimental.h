/* SPDX-License-Identifier: Apache-2.0 OR MIT
 *
 * SPDX-FileCopyrightText: Copyright 2015 Micron Technology, Inc.
 */

/* The interfaces defined in this file are provided only for use by
 * internal components of the HSE library.  They are not part of the
 * HSE library public API and hence are subject to change (e.g.,
 * presence, stability, name, arguments, semantics) without notice.
 */

#ifndef HSE_EXPERIMENTAL_H
#define HSE_EXPERIMENTAL_H

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#include <hse/types.h>

#ifdef __cplusplus
extern "C" {
#endif

#pragma GCC visibility push(default)

/* hse_kvdb_compact() flags */
#define HSE_KVDB_COMPACT_CANCEL   (1u << 0)
#define HSE_KVDB_COMPACT_SAMP_LWM (1u << 1)
#define HSE_KVDB_COMPACT_FULL     (1u << 2)

/** @addtogroup KVDB Key-Value Database (KVDB)
 * @{
 */

/** @brief Status of a compaction request. */
struct hse_kvdb_compact_status {
    unsigned int kvcs_samp_lwm;  /**< Space amp low water mark (%). */
    unsigned int kvcs_samp_hwm;  /**< Space amp high water mark (%). */
    unsigned int kvcs_samp_curr; /**< Current space amp (%). */
    unsigned int kvcs_active;    /**< Non-zero IFF an externally requested compaction underway. */
    unsigned int kvcs_canceled;  /**< Non-zero IFF an externally requested compaction canceled. */
};

/** @brief Request a data compaction operation.
 *
 * In managing the data within an HSE KVDB, there are maintenance activities
 * that occur as background processing. The application may be aware that it is
 * advantageous to do enough maintenance now for the database to be as compact
 * as it ever would be in normal operation.
 *
 * See the function hse_kvdb_compact_status_get().
 *
 * <b>Flags:</b>
 * @arg HSE_KVDB_COMPACT_CANCEL - Cancel an ongoing compaction request.
 * @arg HSE_KVDB_COMPACT_SAMP_LWM - Compact to the space amp low watermark.
 *
 * @note This function is thread safe.
 *
 * @param kvdb: KVDB handle.
 * @param flags: Compaction flags.
 *
 * @remark @p kvdb must not be NULL.
 * @remark @p flags must not be 0.
 *
 * @returns Error status.
 */
hse_err_t
hse_kvdb_compact(struct hse_kvdb *kvdb, unsigned int flags);

/** @brief Get status of an ongoing compaction activity.
 *
 * The caller can examine the fields of the hse_kvdb_compact_status struct to
 * determine the current state of maintenance compaction.
 *
 * @note This function is thread safe.
 *
 * @param kvdb: KVDB handle.
 * @param[out] status: Status of compaction request.
 *
 * @remark @p kvdb must not be NULL.
 * @remark @p status must not be NULL.
 *
 * @returns Error status.
 */
hse_err_t
hse_kvdb_compact_status_get(struct hse_kvdb *kvdb, struct hse_kvdb_compact_status *status);

/**@} KVDB */

/** @addtogroup KVS Key-Value Store (KVS)
 * @{
 */

/** @brief One key of hse_kvs_multi_get(). */
struct hse_kvs_multi_get_entry {
    const void *entry_key; /**< [in] Key. */
    size_t entry_key_len;  /**< [in] Length of the key. */
    const void *entry_val; /**< [out] The value, or NULL if it is not in the buffer. */
    size_t entry_val_len;  /**< [out] Actual length of the value. */
    bool entry_found;      /**< [out] Whether or not the key was found. */
    hse_err_t entry_err;   /**< [out] Error status of this key. */
};

/** @brief Retrieve the values for several keys from the referenced KVS.
 *
 * Finds the same values as one hse_kvs_get() for each key.  Differences are:
 *
 * - Data that has to be read from media is read for many keys in parallel, except
 *   for values that are so large that HSE does not read them through the page
 *   cache (KVS parameter cn_mcache_vmax).
 * - All keys are read from the same snapshot of the KVS, even if @p txn is
 *   NULL.
 *
 * The values are stored one after the other in @p buf, each at an offset that
 * is a multiple of eight.  A value that doesn't fit into what is left of the
 * buffer is not returned.  Its entry then has entry_found set and the actual
 * length in entry_val_len, but entry_val is NULL.  The value can be retrieved with
 * hse_kvs_get() or another call.  The order of the values in the buffer is
 * unspecified, the entries stay in order.
 *
 * With @p buf NULL and @p bufsz zero this checks which keys exist and how long
 * their values are.
 *
 * If the call fails for reasons other than the arguments, then every entry has its
 * own error status, and those without an error are valid.
 *
 * @note This function is thread safe.
 *
 * <b>Flags:</b>
 * @arg 0 - Reserved for future use.
 *
 * @param kvs: KVS handle.
 * @param flags: Flags for operation specialization.
 * @param txn: Transaction context (optional).
 * @param[in,out] entryv: Keys to retrieve.  The same key may occur more than once.
 * @param entryc: Number of entries in @p entryv.
 * @param[in,out] buf: Buffer for the values (optional).
 * @param bufsz: Size of @p buf.
 *
 * @remark @p kvs must not be NULL.
 * @remark @p entryv must not be NULL unless @p entryc is zero.
 * @remark entry_key must not be NULL.
 * @remark entry_key_len must be within the range of [1, HSE_KVS_KEY_LEN_MAX].
 *
 * @returns Error status, the first one if several keys failed.
 */
hse_err_t
hse_kvs_multi_get(
    struct hse_kvs *kvs,
    unsigned int flags,
    struct hse_kvdb_txn *txn,
    struct hse_kvs_multi_get_entry *entryv,
    size_t entryc,
    void *buf,
    size_t bufsz);

/** @brief Number of keys found from a prefix probe operation. */
enum hse_kvs_pfx_probe_cnt {
    HSE_KVS_PFX_FOUND_ZERO = 0, /**< Zero keys found with prefix. */
    HSE_KVS_PFX_FOUND_ONE,      /**< One key found with prefix. */
    HSE_KVS_PFX_FOUND_MUL,      /**< Multiple keys found with prefix. */
};

/** @brief Probe for a prefix.
 *
 * Given a prefix, outputs how many matches were encountered - zero, one or
 * multiple.
 *
 * @note This function is thread safe.
 *
 * <b>Flags:</b>
 * @arg 0 - Reserved for future use.
 *
 * @param kvs: KVS handle.
 * @param flags: Flags for operation specialization.
 * @param txn: Transaction context (optional).
 * @param pfx: Prefix.
 * @param pfx_len: Length of @p pfx.
 * @param[out] found: Zero, one or multiple matches seen.
 * @param[in,out] keybuf: Buffer which will be populated with contents of first
 * seen key.
 * @param keybuf_sz: Size of @p keybuf.
 * @param[out] key_len: Length of first seen key.
 * @param[in,out] valbuf: Buffer which will be populated with value for @p
 * keybuf.
 * @param valbuf_sz: Size of @p valbuf.
 * @param[out] val_len: Length of the value seen.
 *
 * @remark @p kvs must not be NULL.
 * @remark @p pfx must not be NULL.
 * @remark @p pfx_len must be within the range of [1, HSE_KVS_PFX_LEN_MAX].
 * @remark @p found must not be NULL.
 * @remark @p keybuf_sz must be equal to HSE_KVS_KEY_LEN_MAX.
 * @remark @p val_len must not be NULL.
 *
 * @returns Error status.
 */
hse_err_t
hse_kvs_prefix_probe(
    struct hse_kvs *kvs,
    unsigned int flags,
    struct hse_kvdb_txn *txn,
    const void *pfx,
    size_t pfx_len,
    enum hse_kvs_pfx_probe_cnt *found,
    void *keybuf,
    size_t keybuf_sz,
    size_t *key_len,
    void *valbuf,
    size_t valbuf_sz,
    size_t *val_len);

/**@} KVS */

#pragma GCC visibility pop

#ifdef __cplusplus
}
#endif

#endif
