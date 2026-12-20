//
// Created by HOME on 6/4/2026.
//

#ifndef NEXORADB_DOCENGINE_H
#define NEXORADB_DOCENGINE_H

#pragma once

/**
 * @file DocEngine.h
 * @brief NexoraDB - Core Document Engine (NoSQL Layer)
 *
 * @details
 * این فایل هسته اصلی موتور اسناد NexoraDB است. مسئولیت‌های اصلی:
 *  - مدیریت Collections و Schema Validation
 *  - عملیات CRUD با پشتیبانی از BSON
 *  - مدیریت Index و Foreign Key
 *  - مدیریت Transaction (ACID از طریق RocksDB)
 *  - Internal API برای GraphEngine (Iterator سریع روی Collections)
 *
 * @note
 * داده‌ها به فرمت BSON باینری در RocksDB ذخیره می‌شوند.
 * طراحی به گونه‌ای است که GraphEngine بتواند مستقیماً از DocEngine استفاده کند.
 *
 * @architecture
 * ┌─────────────────────────────────────────────────────┐
 * │             Python / Cython Layer                   │
 * ├─────────────────────────────────────────────────────┤
 * │         GraphEngine (in-memory graph)               │
 * │   از DocEngine برای Startup بارگذاری می‌کند         │
 * ├─────────────────────────────────────────────────────┤
 * │              DocEngine (این فایل)                   │
 * │         ذخیره‌سازی، CRUD، Index، Transaction        │
 * ├────────────────────────┬────────────────────────────┤
 * │      QueryLayer        │        RocksDB             │
 * │ Condition/UpdateSpec   │   (Key-Value, BSON)        │
 * │ Evaluator (Match/Apply)│                            │
 * └────────────────────────┴────────────────────────────┘
 */

// ─── QueryLayer (باید قبل از هر چیز دیگری include شود) ───
#include "query/Condition.h"
#include "query/UpdateSpec.h"
#include "RocksTuning.h"
#include "ExecutionControl.h"
#include "PaginationLimits.h"
#include "Operations.h"

// ─── RocksDB ───
#include <rocksdb/db.h>
#include <rocksdb/options.h>
#include <rocksdb/slice.h>
#include <rocksdb/status.h>
#include <rocksdb/transaction_log.h>
#include <rocksdb/utilities/transaction.h>
#include <rocksdb/utilities/transaction_db.h>
#include <rocksdb/write_batch.h>

// ─── Standard Library ───
#include <cstdint>
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <shared_mutex>
#include <thread>
#include <unordered_map>
#include <vector>
#include <array>

// ─────────────────────────────────────────────────────────────
// Namespace: nexora::core
// ─────────────────────────────────────────────────────────────

namespace nexora::security { class SecureDatabase; }
namespace nexora::updater { class RestoreValidationAccess; }
namespace nexora {
    namespace core {

// ══════════════════════════════════════════════════════════════
// §1  خروجی استاندارد عملیات
// ══════════════════════════════════════════════════════════════

/**
 * @struct DBResult
 * @brief خروجی استاندارد تمام توابع عمومی DocEngine
 *
 * @field success   آیا عملیات موفق بود؟
 * @field data      خروجی JSON یا scalar متنی (در صورت موفقیت)
 * @field error_msg پیام خطا (در صورت شکست)
 *
 * @example استفاده در Cython:
 *   result = engine.FindById("users", "u_001")
 *   if result.success:
 *       process(result.data)
 *   else:
 *       log_error(result.error_msg)
 */
        struct DBResult {
            // Declared first: credits outlive every owned string during destruction.
            std::shared_ptr<BudgetLease> memory_lease;
            DBResult()=default;
            DBResult(bool ok,std::string payload,std::string message,std::string code)
                :success(ok),data(std::move(payload)),error_msg(std::move(message)),error_code(std::move(code)) {}
            bool        success   = false;
            std::string data      = "";  ///< JSON یا scalar متنی در API عمومی
            std::string error_msg = "";
            std::string error_code = "";

            /// سازنده‌های کمکی برای راحتی ساخت نتیجه
            static DBResult Ok(std::string payload = "") {
                return {true, std::move(payload), "", ""};
            }
            static DBResult Err(std::string msg, std::string code = "operation_failed") {
                return {false, "", std::move(msg), std::move(code)};
            }
        };

        struct PageResult {
            std::shared_ptr<BudgetLease> memory_lease;
            bool success = false;
            std::string data = "[]";
            std::string continuation_token;
            std::string error_msg;
        };

        enum class BulkWriteMode : uint8_t {
            Atomic = 0,
            OrderedChunks = 1
        };

        struct BulkWriteOptions {
            BulkWriteMode mode = BulkWriteMode::Atomic;
            std::size_t max_operations_per_chunk = 1000;
            std::size_t max_bytes_per_chunk = 4 * 1024 * 1024;
        };

        struct BulkWriteResult {
            bool success = false;
            std::uint64_t processed = 0;
            std::uint64_t modified = 0;
            std::uint64_t committed_chunks = 0;
            std::string last_error;
        };

        struct TransactionSettings {
            std::int64_t lock_timeout_ms = 1000;
            std::int64_t expiration_ms = 30000;
            bool deadlock_detect = true;
            std::int64_t deadlock_detect_depth = 50;
        };

        enum class MutationFaultPoint : uint8_t {
            None = 0,
            AfterDocument = 1,
            AfterIndexes = 2,
            AfterCounter = 3
        };

// ══════════════════════════════════════════════════════════════
// §2  تعریف Schema و Index
// ══════════════════════════════════════════════════════════════

/**
 * @enum FieldType
 * @brief نوع فیلدهای Schema
 */
        enum class FieldType : uint8_t {
            String  = 0,
            Int32   = 1,
            Int64   = 2,
            Float64 = 3,
            Bool    = 4,
            Array   = 5,
            Object  = 6,
            Binary  = 7,
            Null    = 8
        };

/**
 * @struct SchemaField
 * @brief تعریف یک فیلد در Schema
 *
 * @field name        نام فیلد
 * @field type        نوع داده
 * @field required    آیا الزامی است؟
 * @field unique      آیا باید یکتا باشد؟
 * @field default_val مقدار پیش‌فرض (اختیاری)
 */
        struct SchemaField {
            std::string                name;
            FieldType                  type       = FieldType::String;
            bool                       required   = false;
            bool                       unique     = false;
            std::optional<std::string> default_val;
        };

/**
 * @struct SchemaDefinition
 * @brief مجموعه‌ای از فیلدها که Schema یک Collection را می‌سازند
 *
 * @field strict اگر true باشد، فیلدهای ناشناخته رد می‌شوند
 */
        struct SchemaDefinition {
            std::vector<SchemaField> fields;
            bool                     strict = false;
        };

/**
 * @enum IndexType
 * @brief نوع Index
 */
        enum class IndexType : uint8_t {
            SingleField = 0, ///< ایندکس روی یک فیلد
            Compound    = 1, ///< ایندکس ترکیبی (چند فیلد)
            Unique      = 2  ///< ایندکس یکتا
        };

        enum class IndexState : uint8_t {
            Building = 0,
            Ready = 1,
            Failed = 2
        };

/**
 * @struct IndexDefinition
 * @brief تعریف یک Index
 *
 * @field index_name نام ایندکس (باید در Collection یکتا باشد)
 * @field fields     فیلدهای شامل در ایندکس
 * @field type       نوع ایندکس
 */
        struct IndexDefinition {
            std::string              index_name;
            std::vector<std::string> fields;
            IndexType                type = IndexType::SingleField;
            std::string              index_id;
            std::uint32_t            format_version = 3;
            IndexState               state = IndexState::Ready;
            std::string              build_cursor;
            std::string              last_error;
        };

/**
 * @struct ForeignKeyDefinition
 * @brief تعریف یک کلید خارجی
 *
 * @field fk_name        نام کلید خارجی
 * @field local_field    فیلد محلی
 * @field ref_collection Collection مرجع
 * @field ref_field      فیلد مرجع (معمولاً "_id")
 *
 * @graph_note
 * GraphEngine از این تعاریف برای شناخت خودکار edge types استفاده می‌کند:
 * هر ForeignKey = یک نوع edge در گراف.
 * مثال: posts.author_id → users._id = edge نوع "Authored"
 */
        struct ForeignKeyDefinition {
            std::string fk_name;
            std::string local_field;
            std::string ref_collection;
            std::string ref_field = "_id";
        };

// ══════════════════════════════════════════════════════════════
// §3  Internal Graph Iterator API
// ══════════════════════════════════════════════════════════════

/**
 * @brief نوع callback برای iteration روی Documents
 *
 * @details
 * این callback توسط GraphEngine در هنگام Startup برای ساخت گراف استفاده می‌شود.
 * پارامترها:
 *   - doc_id:    شناسه سند
 *   - bson_data: محتوای JSON سازگار با API (نام پارامتر legacy است)
 *
 * اگر callback مقدار false برگرداند، iteration متوقف می‌شود (early exit).
 *
 * @example استفاده در GraphEngine::BuildGraph():
 * ```cpp
 * engine.IterateCollection("users",
 *     [&](const std::string& id, const std::string& bson) -> bool {
 *         graph.AddNode(id, bson);
 *         return true; // ادامه بده
 *     });
 * ```
 */
        using DocumentCallback = std::function<bool(const std::string& doc_id,
                                                    const std::string& bson_data)>;

// ══════════════════════════════════════════════════════════════
// §4  Transaction Handle
// ══════════════════════════════════════════════════════════════

/**
 * @class TxHandle
 * @brief هندل تراکنش که توسط BeginTransaction برگردانده می‌شود
 *
 * @details
 * این کلاس یک wrapper ساده برای rocksdb::Transaction است.
 * کاربر (یا Cython layer) باید این هندل را نگهداری کند و
 * به توابع Tx پاس دهد.
 *
 * @note عمر این شیء باید توسط caller مدیریت شود.
 */
        class TxHandle {
        public:
            TxHandle(rocksdb::Transaction* tx, std::shared_mutex& ddl_mutex,
                     std::shared_ptr<ResourceBudget> pool=ResourceBudget::processDefault())
                    : pool_(std::move(pool)),ddl_guard_(ddl_mutex), tx_(tx) {}
            ~TxHandle() = default;

            // non-copyable, movable
            TxHandle(const TxHandle&)            = delete;
            TxHandle& operator=(const TxHandle&) = delete;
            TxHandle(TxHandle&&)                 = default;
            TxHandle& operator=(TxHandle&&)      = default;

            rocksdb::Transaction* Get()     const noexcept { return tx_.get(); }
            bool                  IsValid() const noexcept { return tx_ != nullptr; }
            void Reset() noexcept {
                tx_.reset();
                credit_.reset();
                if (ddl_guard_.owns_lock()) ddl_guard_.unlock();
            }
            DBResult Admit(size_t payload) {
                CheckExecution();
                if(payload>(SIZE_MAX-4096)/16) return DBResult::Err("transaction reservation overflow","resource_exhausted");
                const auto charge=payload*16+4096;
                try {
                    if(!credit_) credit_=std::make_shared<BudgetLease>(pool_,ResourceBudget::Buffer);
                    if(charge>SIZE_MAX-credit_->bytes()) throw ResourceExhausted("transaction reservation overflow");
                    credit_->resize(credit_->bytes()+charge);
                    return DBResult::Ok();
                } catch(const ResourceExhausted& error) {return DBResult::Err(error.what(),"resource_exhausted");}
            }

        private:
            std::shared_ptr<ResourceBudget> pool_;
            std::shared_ptr<BudgetLease> credit_;
            std::shared_lock<std::shared_mutex> ddl_guard_;
            std::unique_ptr<rocksdb::Transaction> tx_;
        };

// ══════════════════════════════════════════════════════════════
// §5  LookupJoin Result
// ══════════════════════════════════════════════════════════════

/**
 * @struct JoinResult
 * @brief نتیجه یک عملیات LookupJoin
 *
 * @field success نشان‌دهنده موفقیت عملیات
 * @field records لیست اسناد Join شده به صورت BSON string
 * @field error_msg پیام خطا در صورت شکست
 */
        struct JoinResult {
            std::shared_ptr<BudgetLease> memory_lease;
            bool                     success   = false;
            std::vector<std::string> records;  ///< هر عنصر یک سند BSON merge شده است
            std::string              error_msg;
        };

// ══════════════════════════════════════════════════════════════
// §6  کلاس اصلی DocEngine
// ══════════════════════════════════════════════════════════════

/**
 * @class DocEngine
 * @brief موتور اصلی پایگاه داده اسناد NexoraDB
 *
 * @details
 * DocEngine تمام عملیات CRUD، مدیریت Schema، Index و Transaction را
 * روی RocksDB پیاده‌سازی می‌کند. این کلاس:
 *
 *  1. Ordinary APIs support concurrent calls on one live instance. Lifecycle
 *     and raw RocksDB access require external quiescence; TxHandle is confined
 *     to its creating thread. See docs/cpp/THREADING.md for the full contract.
 *  2. **Internal API** برای GraphEngine از طریق `IterateCollection` فراهم است.
 *  3. داده‌ها روی دیسک BSON باینری هستند؛ API سازگار فعلی JSON UTF-8 می‌پذیرد.
 *  4. منطق تطابق (Match) و به‌روزرسانی (Apply) به nexora::query::Evaluator
 *     واگذار شده است — DocEngine فقط ذخیره‌سازی و iteration را مدیریت می‌کند.
 *
 * @section key_format فرمت کلیدهای RocksDB
 * ```
 * data:{collection}:{doc_id}        → BSON سند
 * meta:col:{name}                   → SchemaDefinition serialize شده
 * meta:idx:{collection}:{name}      → IndexDefinition serialize شده
 * meta:fk:{collection}:{name}       → ForeignKeyDefinition serialize شده
 * idx:{collection}:{field}:{value}:{doc_id} → doc_id (برای index lookup)
 * seq:{collection}                  → شمارنده اسناد
 * ```
 */
        class DocEngine {
        public:
            // ──────────────────────────────────────────────────────────
            // 6.1  چرخه حیات (Lifecycle)
            // ──────────────────────────────────────────────────────────

            /**
             * @brief سازنده - RocksDB را باز می‌کند
             * @param db_path مسیر دایرکتوری RocksDB
             *
             * @throws std::runtime_error اگر باز کردن دیتابیس شکست بخورد
             *
             * @example
             *   auto engine = std::make_unique<DocEngine>("/data/nexoradb");
             */
            explicit DocEngine(
                    const std::string& db_path,
                    const TransactionSettings& transaction_settings = {},const RocksSettings& rocks_settings={});
            RocksMetrics GetRocksMetrics() const;
            DBResult FlushStorage(); // Maintenance flush, not a replacement for sync durability.

            /**
             * @brief مخرب - اتصال RocksDB را می‌بندد
             */
            ~DocEngine();

            // non-copyable
            DocEngine(const DocEngine&)            = delete;
            DocEngine& operator=(const DocEngine&) = delete;

            /**
             * @brief بررسی سلامت اتصال به دیتابیس
             * @return true اگر RocksDB سالم و قابل استفاده باشد
             */
            bool IsHealthy() const noexcept;
            DBResult CreateCheckpoint(const std::string& destination);
            DBResult IntegrityCheck(bool verify_indexes=true) const;
            DBResult FormatVersions() const;
            DBResult UpgradeFormatManifest();
            static DBResult InspectStore(const std::string& path);
            static DBResult MigrateIndexFormatCopy(const std::string& source,const std::string& destination,
                bool dry_run=true,const std::function<void(uint64_t)>& progress={});
            void PauseDocumentMigration(); // Offline maintenance; no active caller transaction.
            std::string OperationMetrics() const;
            void ConfigureQueryTuning(bool read_cache_admission, bool smart_indexes) noexcept;
            std::string QueryTuning() const;
            std::string DrainSlowQueries();
            void ConfigureSlowQueries(uint64_t threshold_us,size_t capacity=128);
            std::string HealthReport() const;
            DBResult PrepareShutdown(); // Caller must first stop accepting requests.
            std::string MemoryReport(); // Estimates overlap; not a total RSS accounting.
            std::shared_ptr<ResourceBudget> ExecutionBudget() const { return rocks_settings_.execution_budget ? rocks_settings_.execution_budget : ResourceBudget::processDefault(); }
            std::string DurabilityReport() const; // Effective document settings, not a graph/replication guarantee.

            /** Test-only one-shot fault injection. Configure with mutations idle;
             * optional callback runs at the boundary before returning the error. */
            void SetMutationFaultPointForTesting(
                    MutationFaultPoint point,
                    void (*on_fault)() noexcept = nullptr) noexcept;
            void PauseIndexBuildAfterChunksForTesting(
                    std::uint32_t chunks) noexcept;

            // ──────────────────────────────────────────────────────────
            // 6.2  مدیریت Collection و Schema
            // ──────────────────────────────────────────────────────────

            /**
             * @brief یک Collection جدید ایجاد می‌کند
             * @param collection_name نام Collection (مثلاً "users")
             * @param schema          (اختیاری) تعریف Schema اولیه
             * @return DBResult با success=true اگر موفق باشد
             *
             * @note اگر Collection از قبل وجود داشته باشد، خطا برمی‌گرداند.
             *
             * @example
             *   SchemaDefinition schema;
             *   schema.fields.push_back({"username", FieldType::String, true, true});
             *   schema.fields.push_back({"email",    FieldType::String, true, true});
             *   auto r = engine.CreateCollection("users", schema);
             */
            DBResult CreateCollection(const std::string&                     collection_name,
                                      const std::optional<SchemaDefinition>& schema = std::nullopt);

            /**
             * @brief یک Collection و تمام داده‌های آن را حذف می‌کند
             * @param collection_name نام Collection
             * @return DBResult
             *
             * @warning این عملیات برگشت‌ناپذیر است.
             */
            DBResult DropCollection(const std::string& collection_name);

            /**
             * @brief Schema Validation یک Collection را تنظیم یا به‌روز می‌کند
             * @param collection_name نام Collection
             * @param schema          تعریف Schema جدید
             * @return DBResult
             *
             * @note این تابع Schema موجود را جایگزین می‌کند (overwrite).
             */
            DBResult SetSchemaValidation(const std::string&      collection_name,
                                         const SchemaDefinition& schema);

            /**
             * @brief بررسی وجود یک Collection
             * @param collection_name نام Collection
             * @return true اگر Collection وجود داشته باشد
             */
            bool CollectionExists(const std::string& collection_name) const;

            // ──────────────────────────────────────────────────────────
            // 6.3  مدیریت Index
            // ──────────────────────────────────────────────────────────

            /**
             * @brief یک Index جدید روی Collection ایجاد می‌کند
             * @param collection_name نام Collection
             * @param index_def       تعریف Index
             * @return DBResult
             *
             * @details
             * پس از ایجاد Index، تمام اسناد موجود بازنویسی می‌شوند (index rebuild).
             *
             * @example
             *   IndexDefinition idx;
             *   idx.index_name = "idx_username";
             *   idx.fields     = {"username"};
             *   idx.type       = IndexType::Unique;
             *   engine.CreateIndex("users", idx);
             */
            DBResult CreateIndex(const std::string&     collection_name,
                                 const IndexDefinition& index_def);

            /**
             * @brief یک Index را حذف می‌کند
             * @param collection_name نام Collection
             * @param index_name      نام Index
             * @return DBResult
             */
            DBResult DropIndex(const std::string& collection_name,
                               const std::string& index_name);

            /** Rebuild all indexes and migrate legacy physical keys to v2. */
            DBResult RebuildIndexes(const std::string& collection_name);
            DBResult ResumeIndexBuild(const std::string& collection_name,
                                      const std::string& index_name);
            DBResult CleanupIndexBuild(const std::string& collection_name,
                                       const std::string& index_name);

            // ──────────────────────────────────────────────────────────
            // 6.4  مدیریت Foreign Key
            // ──────────────────────────────────────────────────────────

            /**
             * @brief یک Foreign Key تعریف می‌کند
             * @param collection_name نام Collection مبدا
             * @param fk_def          تعریف Foreign Key
             * @return DBResult
             *
             * @details
             * Foreign Key‌ها در InsertOne/InsertMany و UpdateById/UpdateMany بررسی می‌شوند.
             *
             * @example (ارتباط posts → users)
             *   ForeignKeyDefinition fk;
             *   fk.fk_name        = "fk_author";
             *   fk.local_field    = "author_id";
             *   fk.ref_collection = "users";
             *   fk.ref_field      = "_id";
             *   engine.AddForeignKey("posts", fk);
             *
             * @graph_note
             *   GraphEngine از FK‌ها برای تشخیص خودکار edge types استفاده می‌کند.
             *   هر FK = یک نوع edge در گراف.
             */
            DBResult AddForeignKey(const std::string&          collection_name,
                                   const ForeignKeyDefinition& fk_def);

            /**
             * @brief یک Foreign Key را حذف می‌کند
             * @param collection_name نام Collection
             * @param fk_name         نام Foreign Key
             * @return DBResult
             */
            DBResult DropForeignKey(const std::string& collection_name,
                                    const std::string& fk_name);

            // ──────────────────────────────────────────────────────────
            // 6.5  CRUD - Insert
            // ──────────────────────────────────────────────────────────

            /**
             * @brief یک سند جدید درج می‌کند
             * @param collection_name نام Collection
             * @param bson_document   سند JSON UTF-8 (نام پارامتر برای سازگاری حفظ شده)
             * @return DBResult با data برابر doc_id سند ایجاد شده
             *
             * @details
             * - اگر سند شامل "_id" نباشد، یک UUID v4 اختصاص داده می‌شود.
             * - Schema Validation اعمال می‌شود.
             * - Index‌ها به‌روز می‌شوند.
             * - Foreign Key‌ها بررسی می‌شوند.
             * - اگر `_id` از قبل وجود داشته باشد، عملیات رد می‌شود.
             *
             * @example
             *   std::string bson = R"({"username":"alice","email":"alice@test.com"})";
             *   auto r = engine.InsertOne("users", bson);
             *   std::string new_id = r.data;
             */
            DBResult InsertOne(const std::string& collection_name,
                               const std::string& bson_document);

            /**
             * @brief چندین سند را در یک عملیات اتمیک درج می‌کند
             * @param collection_name نام Collection
             * @param bson_documents  لیست اسناد BSON
             * @return DBResult با data برابر JSON آرایه doc_id‌های ایجاد شده
             *
             * @details در یک RocksDB Transaction اجرا می‌شود و در صورت وجود
             * `_id` تکراری، کل batch بدون تغییر rollback می‌شود.
             */
            DBResult InsertMany(const std::string&              collection_name,
                                const std::vector<std::string>& bson_documents);
            // Raw BSON documents; same atomicity, constraints and durability as JSON.
            DBResult InsertManyBson(const std::string& collection_name,
                                    const std::vector<std::string>& documents);
            // Caller pins immutable input storage until this synchronous call
            // returns. Validation and owned storage encoding are unchanged.
            DBResult InsertManyBsonViews(const std::string& collection_name,
                                        const std::vector<std::string_view>& documents);
            // Explicit bulk-ingestion mode: excludes foreground mutations,
            // active transactions and migration for one bounded atomic batch.
            // Complex schemas/FKs/unique/building indexes use the normal path.
            DBResult InsertManyBsonIngest(const std::string& collection_name,
                                         const std::vector<std::string_view>& documents);

            /**
             * @brief Bulk insert با semantics صریح.
             * @details در حالت Atomic همان all-or-nothing است. در حالت
             * OrderedChunks هر chunk اتمیک commit می‌شود، پردازش روی اولین
             * خطا متوقف می‌شود و نتیجه تعداد commitهای قطعی را گزارش می‌کند.
             * سند بزرگ‌تر از byte limit به‌تنهایی در یک chunk قرار می‌گیرد.
             */
            BulkWriteResult InsertManyBulk(
                    const std::string& collection_name,
                    const std::vector<std::string>& bson_documents,
                    const BulkWriteOptions& options = {});

            // ──────────────────────────────────────────────────────────
            // 6.6  CRUD - Find
            // ──────────────────────────────────────────────────────────

            /**
             * @brief یک سند را بر اساس ID بازیابی می‌کند
             * @param collection_name نام Collection
             * @param doc_id          شناسه سند
             * @return DBResult با data برابر JSON فشرده سند
             *
             * @details O(1) — مستقیماً از RocksDB با key می‌خواند.
             */
            DBResult FindById(const std::string& collection_name,
                              const std::string& doc_id);

            /**
             * @brief اسناد را بر اساس شروط جستجو می‌کند
             * @param collection_name نام Collection
             * @param condition       شرط جستجو (از nexora::query::Condition)
             * @param limit           حداکثر تعداد نتایج (0 = بدون محدودیت)
             * @param skip            تعداد نتایج برای skip (pagination)
             * @return DBResult با data برابر JSON آرایه اسناد
             *
             * @details
             * ارزیابی شرط از طریق nexora::query::Evaluator انجام می‌شود.
             * اگر Condition روی فیلد indexed باشد، از Index استفاده می‌کند.
             */
            DBResult FindMany(const std::string&              collection_name,
                              const nexora::query::Condition& condition,
                              uint32_t                        limit = 0,
                              uint32_t                        skip  = 0);

            DBResult ExplainPlan(
                    const std::string& collection_name,
                    const nexora::query::Condition& condition,
                    bool force_full_scan = false);

            DBResult FindManyFullScanForTesting(
                    const std::string& collection_name,
                    const nexora::query::Condition& condition,
                    std::uint32_t limit = 0,
                    std::uint32_t skip = 0);

            PageResult FindPage(
                    const std::string& collection_name,
                    const nexora::query::Condition& condition,
                    std::uint32_t limit,
                    const std::string& continuation_token = "",
                    size_t max_bytes=pagination::kDefaultBytes,
                    const std::vector<std::array<std::string,3>>& joins = {});
            void ClosePage(const std::string& continuation_token);

            // ──────────────────────────────────────────────────────────
            // 6.7  CRUD - Update
            // ──────────────────────────────────────────────────────────

            /**
             * @brief یک سند را بر اساس ID به‌روز می‌کند
             * @param collection_name نام Collection
             * @param doc_id          شناسه سند
             * @param update_spec     مشخصات به‌روزرسانی (از nexora::query::UpdateSpec)
             * @return DBResult با data برابر "1" (موفق) یا "0"
             *
             * @details
             * اعمال update از طریق nexora::query::Evaluator::Apply انجام می‌شود.
             * Index‌های مرتبط به‌روز می‌شوند.
             */
            DBResult UpdateById(const std::string&               collection_name,
                                const std::string&               doc_id,
                                const nexora::query::UpdateSpec& update_spec);

            /**
             * @brief چندین سند منطبق با شرط را به‌روز می‌کند
             * @param collection_name نام Collection
             * @param condition       شرط انتخاب اسناد
             * @param update_spec     مشخصات به‌روزرسانی
             * @return DBResult با data برابر تعداد اسناد تغییر یافته
             */
            DBResult UpdateMany(const std::string&               collection_name,
                                const nexora::query::Condition&  condition,
                                const nexora::query::UpdateSpec& update_spec);

            BulkWriteResult UpdateManyBulk(
                    const std::string& collection_name,
                    const nexora::query::Condition& condition,
                    const nexora::query::UpdateSpec& update_spec,
                    const BulkWriteOptions& options = {});

            // ──────────────────────────────────────────────────────────
            // 6.8  CRUD - Delete
            // ──────────────────────────────────────────────────────────

            /**
             * @brief یک سند را بر اساس ID حذف می‌کند
             * @param collection_name نام Collection
             * @param doc_id          شناسه سند
             * @return DBResult با data برابر "1" (حذف شد) یا "0" (پیدا نشد)
             */
            DBResult DeleteById(const std::string& collection_name,
                                const std::string& doc_id);

            /**
             * @brief چندین سند منطبق با شرط را حذف می‌کند
             * @param collection_name نام Collection
             * @param condition       شرط انتخاب اسناد
             * @return DBResult با data برابر تعداد اسناد حذف شده
             *
             * @warning برگشت‌ناپذیر است. پیشنهاد می‌شود در Transaction انجام شود.
             */
            DBResult DeleteMany(const std::string&              collection_name,
                                const nexora::query::Condition& condition);

            BulkWriteResult DeleteManyBulk(
                    const std::string& collection_name,
                    const nexora::query::Condition& condition,
                    const BulkWriteOptions& options = {});

            // ──────────────────────────────────────────────────────────
            // 6.9  Internal API برای GraphEngine
            // ──────────────────────────────────────────────────────────

            /**
             * @brief تمام اسناد یک Collection را با callback پردازش می‌کند
             * @param collection_name نام Collection (مثلاً "users" یا "posts")
             * @param callback        تابعی که برای هر سند فراخوانی می‌شود
             * @param batch_size      اندازه batch برای بهینه‌سازی (پیش‌فرض: 100)
             *
             * @details
             * **این تابع برای استفاده GraphEngine در Startup طراحی شده است.**
             *
             * - از RocksDB Iterator با fill_cache=false استفاده می‌کند (مناسب bulk scan).
             * - اگر callback مقدار false برگرداند، iteration زودهنگام متوقف می‌شود.
             * - این تابع DBResult برنمی‌گرداند چون برای internal use است.
             *
             * @example استفاده در GraphEngine::BuildGraph()
             * ```cpp
             * // مرحله ۱: بارگذاری nodes
             * doc_engine_.IterateCollection("users",
             *     [this](const std::string& id, const std::string& bson) -> bool {
             *         nexora::query::Evaluator eval;
             *         auto username = eval.ExtractField(bson, "username");
             *         user_nodes_[id] = {id, username.raw};
             *         return true;
             *     });
             *
             * // مرحله ۲: بارگذاری edges
             * doc_engine_.IterateCollection("posts",
             *     [this](const std::string& id, const std::string& bson) -> bool {
             *         nexora::query::Evaluator eval;
             *         auto author = eval.ExtractField(bson, "author_id");
             *         if (author.found) AddEdge(author.raw, id, "Authored");
             *         return true;
             *     });
             * ```
             */
            void IterateCollection(const std::string&      collection_name,
                                   const DocumentCallback& callback,
                                   uint32_t                batch_size = 100) const;

            /**
             * @brief تعداد اسناد یک Collection را بدون بارگذاری داده برمی‌گرداند
             * @param collection_name نام Collection
             * @return تعداد اسناد (یا -1 در صورت خطا)
             *
             * @details O(1) از شمارنده داخلی.
             *
             * @example در GraphEngine برای pre-allocate:
             *   size_t count = engine.GetCollectionSize("users");
             *   user_nodes_.reserve(count);
             */
            int64_t GetCollectionSize(const std::string& collection_name) const;

            /**
             * @brief شمارنده ذخیره‌شده Collection را از روی اسناد واقعی بازسازی می‌کند.
             * @return تعداد نهایی اسناد در DBResult::data
             */
            DBResult ReconcileCollectionCounter(
                    const std::string& collection_name);

            /**
             * @brief یک range از اسناد را بر اساس ID prefix بازیابی می‌کند
             * @param collection_name نام Collection
             * @param id_prefix       پیشوند ID (برای range scan)
             * @param max_count       حداکثر تعداد (0 = همه)
             * @return لیست جفت‌های (doc_id, bson_data)
             *
             * @details
             * برای GraphEngine مفید است که می‌خواهد بخشی از داده‌ها را بارگذاری کند
             * (partial graph load یا shard-based loading).
             */
            std::vector<std::pair<std::string, std::string>>
            GetDocumentRange(const std::string& collection_name,
                             const std::string& id_prefix = "",
                             uint32_t           max_count  = 0) const;

            // ──────────────────────────────────────────────────────────
            // 6.10  LookupJoin
            // ──────────────────────────────────────────────────────────

            /**
             * @brief دو Collection را بر اساس یک فیلد مشترک Join می‌کند
             * @param from_collection Collection مبدا
             * @param from_field      فیلد join در مبدا (مثلاً "author_id")
             * @param to_collection   Collection مقصد
             * @param to_field        فیلد join در مقصد (مثلاً "_id")
             * @param condition       شرط فیلتر روی from_collection
             * @param limit           حداکثر نتایج
             * @return JoinResult با لیست اسناد merge شده
             *
             * @details
             * LEFT LOOKUP JOIN انجام می‌دهد.
             * نتیجه: from_doc + field "__joined__" حاوی to_doc
             *
             * @example
             *   Condition cond = Condition::Leaf("likes", Op::GT, "100", ValueType::Int64);
             *   auto result = engine.LookupJoin("posts", "author_id", "users", "_id", cond, 20);
             */
            JoinResult LookupJoin(const std::string&              from_collection,
                                  const std::string&              from_field,
                                  const std::string&              to_collection,
                                  const std::string&              to_field,
                                  const nexora::query::Condition& condition,
                                  uint32_t                        limit = 0);

            // ──────────────────────────────────────────────────────────
            // 6.11  مدیریت Transaction
            // ──────────────────────────────────────────────────────────

            /**
             * @brief یک Transaction جدید شروع می‌کند
             * @return unique_ptr به TxHandle (در صورت خطا nullptr)
             *
             * @details Atomic document/index/counter writes via TransactionDB.
             * Default reads are Read Committed with read-your-writes, NOT
             * snapshot isolation or general Serializable. See
             * docs/cpp/ISOLATION_CONSTRAINTS_FA.md; for_update locks point keys.
             *
             * @example
             *   auto tx = engine.BeginTransaction();
             *   engine.InsertOneTx(*tx, "messages", msg_bson);
             *   engine.UpdateByIdTx(*tx, "users", user_id, update_spec);
             *   engine.CommitTransaction(*tx);
             */
            std::unique_ptr<TxHandle> BeginTransaction();

            /**
             * @brief یک Transaction را Commit می‌کند
             * @param tx_handle هندل Transaction
             * @return DBResult
             *
             * @note بعد از Commit، هندل دیگر قابل استفاده نیست.
             */
            DBResult CommitTransaction(TxHandle& tx_handle);

            /**
             * @brief یک Transaction را Rollback می‌کند
             * @param tx_handle هندل Transaction
             * @return DBResult
             */
            DBResult RollbackTransaction(TxHandle& tx_handle);

            // ──────────────────────────────────────────────────────────
            // 6.12  CRUD درون Transaction (Tx variants)
            // ──────────────────────────────────────────────────────────

            /** @brief InsertOne درون یک Transaction */
            DBResult InsertOneTx(TxHandle&          tx_handle,
                                 const std::string& collection_name,
                                 const std::string& bson_document);

            /** @brief UpdateById درون یک Transaction (با GetForUpdate lock) */
            DBResult UpdateByIdTx(TxHandle&                        tx_handle,
                                  const std::string&               collection_name,
                                  const std::string&               doc_id,
                                  const nexora::query::UpdateSpec& update_spec);

            /** @brief DeleteById درون یک Transaction (با GetForUpdate lock) */
            DBResult DeleteByIdTx(TxHandle&          tx_handle,
                                  const std::string& collection_name,
                                  const std::string& doc_id);

            /** @brief FindById درون یک Transaction (با دید به uncommitted تغییرات) */
            DBResult FindByIdTx(TxHandle&          tx_handle,
                                const std::string& collection_name,
                                const std::string& doc_id, bool for_update = false);

            // ──────────────────────────────────────────────────────────
            // 6.13  توابع کمکی
            // ──────────────────────────────────────────────────────────

            /**
             * @brief تعداد اسناد منطبق با شرط را شمارش می‌کند
             * @param collection_name نام Collection
             * @param condition       شرط (اگر IsEmpty باشد، از شمارنده O(1) استفاده می‌شود)
             * @return DBResult با data برابر تعداد به صورت string
             */
            DBResult Count(const std::string&              collection_name,
                           const nexora::query::Condition& condition);

            /**
             * @brief بررسی وجود حداقل یک سند منطبق با شرط
             * @return DBResult با data برابر "true" یا "false"
             *
             * @details بهینه‌تر از Count — به محض یافتن اولین نتیجه متوقف می‌شود.
             */
            DBResult Exists(const std::string&              collection_name,
                            const nexora::query::Condition& condition);

            // ──────────────────────────────────────────────────────────
            // 6.14  دسترسی به پیکربندی (برای GraphEngine)
            // ──────────────────────────────────────────────────────────

            /**
             * @brief تعریف Schema یک Collection را برمی‌گرداند
             * @return optional<SchemaDefinition> — nullopt اگر وجود نداشته باشد
             *
             * @graph_note GraphEngine از این برای شناخت ساختار node fields استفاده می‌کند.
             */
            std::optional<SchemaDefinition> GetSchema(const std::string& collection_name) const;

            /**
             * @brief تمام Foreign Key‌های یک Collection را برمی‌گرداند
             *
             * @graph_note
             *   GraphEngine از این برای کشف خودکار edge types استفاده می‌کند:
             *   هر FK = یک نوع edge در گراف.
             *   ```cpp
             *   auto fks = engine.GetForeignKeys("posts");
             *   // fks[0] = {fk_author, author_id, users, _id}
             *   // → edge نوع "Authored" از posts.author_id به users._id
             *   ```
             */
            std::vector<ForeignKeyDefinition> GetForeignKeys(const std::string& collection_name) const;

            /**
             * @brief تمام Index‌های یک Collection را برمی‌گرداند
             */
            std::vector<IndexDefinition> GetIndexes(const std::string& collection_name) const;

            /**
             * @brief لیست تمام Collection‌های موجود را برمی‌گرداند
             * @return مثال: ["users", "posts", "messages", "reactions"]
             */
            std::vector<std::string> ListCollections() const;

            /**
             * @brief مقدار RAM فعلی مصرف‌شده توسط process دیتابیس، بر حسب byte.
             *
             * @note در build لینوکسی از RSS پردازش خوانده می‌شود.
             */
            uint64_t GetRamUsageBytes() const;

            /**
             * @brief فضای دیسک اشغال‌شده توسط دایرکتوری RocksDB، بر حسب byte.
             */
            uint64_t GetDiskUsageBytes() const;

            /**
             * Convert legacy JSON values to the current BSON envelope in bounded
             * transactions. The operation is idempotent and crash-resumable.
             * Normal applications do not need to call it: an idle worker invokes
             * it automatically. It is public for maintenance and diagnostics.
             */
            DBResult MigrateLegacyDocuments(
                    std::size_t max_documents = 1000,
                    std::size_t max_bytes = 4U * 1024U * 1024U);

            // ──────────────────────────────────────────────────────────
            // 6.15  Internal database users (system collection)
            // ──────────────────────────────────────────────────────────

            /**
             * @brief ساخت کاربر داخلی دیتابیس در collection مخفی.
             *
             * @note فقط backend trusted مثل FastAPI باید این متد را صدا بزند.
             */
            DBResult CreateInternalUser(const std::string& user_json);

            /**
             * @brief دریافت کاربر داخلی دیتابیس بر اساس username.
             */
            DBResult GetInternalUser(const std::string& username);

            /**
             * @brief جایگزینی کامل سند کاربر داخلی بر اساس username.
             */
            DBResult UpdateInternalUser(const std::string& username,
                                        const std::string& user_json);

            /**
             * @brief حذف منطقی کاربر داخلی با status="deleted".
             */
            DBResult DeleteInternalUser(const std::string& username);

            // ──────────────────────────────────────────────────────────
            // 6.16  Internal application tokens (system collection)
            // ──────────────────────────────────────────────────────────

            DBResult CreateInternalAppToken(const std::string& token_id,
                                            const std::string& token_json);
            DBResult ListInternalAppTokens() const;
            DBResult DeleteInternalAppToken(const std::string& token_id);
            bool IsInternalAppTokenActive(const std::string& token_id) const;

        private:
            // ──────────────────────────────────────────────────────────
            // 6.17  پیاده‌سازی‌های داخلی
            // ──────────────────────────────────────────────────────────

            friend struct PageSessionTestAccess;
            friend class nexora::security::SecureDatabase;
            // Offline executable only: validates a private restored copy, never exported to Python.
            friend class nexora::updater::RestoreValidationAccess;
            DocEngine(const std::string&, const TransactionSettings&, const RocksSettings&, bool native_access);
            bool native_iam_ = false;
            std::string db_path_;
            mutable OperationsState operations_;
            std::atomic<uint8_t> query_tuning_{3}; // Read admission + query index selection. Never disables index maintenance.
            std::atomic<uint64_t> migration_foreground_grants_{0};
            RocksSettings rocks_settings_;
            std::shared_ptr<RocksResources> rocks_resources_;
            mutable std::atomic<uint64_t> multiget_calls_{0},multiget_keys_{0};

            /// RocksDB TransactionDB; isolation/durability are explicitly scoped.
            std::unique_ptr<rocksdb::TransactionDB,
                    std::function<void(rocksdb::TransactionDB*)>> txn_db_;

            rocksdb::Options              db_options_;
            rocksdb::TransactionDBOptions txn_db_options_;
            const rocksdb::WriteOptions   write_options_{};
            const rocksdb::ReadOptions    read_options_{};
            rocksdb::TransactionOptions   transaction_options_;
            mutable std::shared_mutex index_ddl_mutex_;
            std::atomic<MutationFaultPoint> mutation_fault_point_{
                    MutationFaultPoint::None};
            std::atomic<void (*)() noexcept> mutation_fault_callback_{nullptr};
            std::atomic<std::uint32_t> pause_index_build_chunks_{0};
            mutable std::atomic<std::int64_t> last_user_activity_ns_{0};
            std::mutex document_migration_mutex_;
            std::jthread document_migration_worker_;

            struct PageSession {
                // Metadata admission only; pinned RocksDB versions are included in sizing headroom.
                std::shared_ptr<BudgetLease> memory_credit;
                std::shared_ptr<const rocksdb::Snapshot> snapshot;
                std::mutex scan_mutex;
                std::string collection;
                nexora::query::Condition condition;
                std::vector<std::array<std::string,3>> joins;
                uint64_t join_metadata_epoch=0;
                std::chrono::steady_clock::time_point expires_at;
                std::chrono::steady_clock::time_point created_at;
            };
            std::mutex page_sessions_mutex_;
            std::atomic<uint64_t> active_query_executions_{0};
            std::unordered_map<std::string, std::shared_ptr<PageSession>> page_sessions_;
            std::jthread page_reaper_worker_;
            // Includes snapshots retired by ClosePage but still held by a call.
            std::shared_ptr<std::atomic<std::size_t>> page_live_snapshots_ =
                std::make_shared<std::atomic<std::size_t>>(0);
            void PrunePageSessionsLocked() {
                const auto now = PageSessionNow();
                for (auto it=page_sessions_.begin(); it!=page_sessions_.end();) {
                    if (it->second->expires_at<=now && it->second.use_count()==1)
                        it=page_sessions_.erase(it);
                    else ++it;
                }
            }
            // Accessed only under page_sessions_mutex_; no public clock control.
            std::optional<std::chrono::steady_clock::time_point> page_now_for_testing_;
            std::chrono::steady_clock::time_point PageSessionNow() const {
                return page_now_for_testing_.value_or(std::chrono::steady_clock::now());
            }

            struct MutationMetadata {
                SchemaDefinition schema;
                std::vector<ForeignKeyDefinition> foreign_keys;
                std::vector<IndexDefinition> indexes;
            };

            mutable std::mutex metadata_cache_mutex_;
            mutable std::unordered_map<std::string,MutationMetadata> metadata_cache_;
            mutable uint64_t metadata_epoch_=0;
            mutable size_t metadata_writers_=0;
            std::mutex metadata_gates_mutex_;
            std::unordered_map<std::string,std::weak_ptr<std::recursive_mutex>> metadata_gates_;
            std::shared_ptr<std::recursive_mutex> MetadataGate(const std::string& collection) {
                std::lock_guard lock(metadata_gates_mutex_);
                if (auto existing=metadata_gates_[collection].lock()) return existing;
                if (metadata_gates_.size()>256) {
                    for (auto it=metadata_gates_.begin();it!=metadata_gates_.end();) {
                        if (it->second.expired()) it=metadata_gates_.erase(it); else ++it;
                    }
                }
                auto gate=std::make_shared<std::recursive_mutex>(); metadata_gates_[collection]=gate;
                return gate;
            }
            // Invalidate on entry AND exit, including failed/partial DDL and
            // online-build state transitions. Nested changes are supported.
            struct MetadataChange {
                DocEngine& engine;
                std::shared_ptr<std::recursive_mutex> gate;
                std::unique_lock<std::recursive_mutex> guard;
                MetadataChange(DocEngine& value,const std::string& collection)
                    :engine(value),gate(value.MetadataGate(collection)),guard(*gate) {
                    std::lock_guard lock(engine.metadata_cache_mutex_);
                    ++engine.metadata_writers_; ++engine.metadata_epoch_;
                    engine.metadata_cache_.clear();
                }
                ~MetadataChange() {
                    std::lock_guard lock(engine.metadata_cache_mutex_);
                    --engine.metadata_writers_; ++engine.metadata_epoch_;
                    engine.metadata_cache_.clear();
                }
            };

            class MutationBuilder;
            JoinResult LookupJoinImpl(const std::string&,const std::string&,const std::string&,const std::string&,
                                      const nexora::query::Condition&,uint32_t);
            DBResult InsertOneImpl(const std::string&,const std::string&);
            DBResult InsertManyImpl(const std::string&,const std::vector<std::string_view>&, bool bson_input = false);
            DBResult FindByIdImpl(const std::string&,const std::string&);
            DBResult UpdateByIdImpl(const std::string&,const std::string&,const nexora::query::UpdateSpec&);
            DBResult DeleteByIdImpl(const std::string&,const std::string&);
            void RecordOperation(OperationsState::Kind,uint64_t,const DBResult&,const nlohmann::json& plan={}) const noexcept;
            template<class Fn> DBResult Observe(OperationsState::Kind kind,Fn fn) {
                const auto started=std::chrono::steady_clock::now();
                const auto elapsed=[&] { return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now()-started).count(); };
                try { CheckExecution();auto result=fn(); RecordOperation(kind,elapsed(),result); return result; }
                catch(const OperationCancelled& error) { auto result=DBResult::Err(error.what(),"execution_cancelled");RecordOperation(kind,elapsed(),result);return result; }
                catch(const ResourceExhausted& error) { auto result=DBResult::Err(error.what(),"resource_exhausted");RecordOperation(kind,elapsed(),result);return result; }
                catch(...) { RecordOperation(kind,elapsed(),DBResult::Err("exception")); throw; }
            }

            struct QueryExecution {
                DBResult result;
                std::string index_name;
                std::string scan_type = "full_scan";
                std::uint64_t scanned_index_entries = 0;
                std::uint64_t scanned_documents = 0;
                std::uint64_t matched_documents = 0;
            };

            QueryExecution ExecuteQuery(
                    const std::string& collection_name,
                    const nexora::query::Condition& condition,
                    std::uint32_t limit,
                    std::uint32_t skip,
                    bool force_full_scan,const rocksdb::Snapshot* shared_epoch=nullptr,bool ddl_already_locked=false,bool count_only=false);
            QueryExecution ExecuteQueryImpl(const std::string&,const nexora::query::Condition&,std::uint32_t,
                std::uint32_t,bool,const rocksdb::Snapshot*,bool,bool);

            rocksdb::Status InjectMutationFaultIfRequested(
                    MutationFaultPoint point) noexcept;

            static rocksdb::Status EncodeDocumentForStorage(
                    const std::string& json_document,
                    std::string& stored_document);
            static rocksdb::Status DecodeStoredDocument(
                      std::string_view stored_document,
                    std::string& json_document);
            rocksdb::Status MigrateLegacyDocumentsChunk(
                    std::size_t max_documents,
                    std::size_t max_bytes,
                    std::size_t& migrated,
                    bool& complete);
            void RunDocumentMigrationWorker(std::stop_token stop_token);
            void TouchUserActivity() const noexcept;

            // ─── متدهای کمکی خصوصی ───

            static std::string MakeDocKey(const std::string& collection,
                                          const std::string& doc_id);

            static std::string MakeMetaKey(const std::string& type,
                                           const std::string& collection,
                                           const std::string& name = "");

            static std::string MakeIndexKey(const std::string& collection,
                                            const std::string& field,
                                            const std::string& value,
                                            const std::string& doc_id);

            rocksdb::Status LoadMutationMetadata(
                    const std::string& collection_name,
                    MutationMetadata& metadata) const;

            rocksdb::Status ValidateForeignKeysChecked(
                    const std::vector<ForeignKeyDefinition>& foreign_keys,
                    const std::string& bson_document,
                    std::string& validation_error,
                    rocksdb::Transaction* transaction = nullptr
                    ) const;

            // Conservative latch remains true after the last FK is dropped
            // until reopen. Atomic because internal auth mutations also read it.
            std::atomic<bool> has_foreign_keys_{false};
            rocksdb::Status LockConstraintGuard(rocksdb::Transaction* transaction) const;
            rocksdb::Status CheckIncomingReferences(const std::string& collection,
                    const std::string& id, const std::string& old_document,
                    const std::string* replacement, rocksdb::Transaction* transaction) const;
            rocksdb::Status CheckForeignKeyDdl(const std::string& collection,
                    const std::string* field = nullptr) const;

            static bool IsReservedCollectionName(const std::string& name);

            bool EnsureInternalCollections();

            bool ValidateInternalUserDocument(const std::string& user_json,
                                              std::string&       username_out,
                                              std::string&       error_out) const;

            bool ApplyInsertDefaults(std::string& document, const SchemaDefinition& schema,
                                     std::string& error, std::string* encoded = nullptr) const;
            bool ValidateDocument(const std::string&      bson_document,
                                  const SchemaDefinition& schema,
                                  std::string&            error_out) const;

            /**
             * @brief استخراج مقدار یک فیلد — از Evaluator استفاده می‌کند
             * @note فراخوانی thread_local Evaluator برای جلوگیری از ساخت مکرر
             */
            static std::string ExtractField(const std::string& bson,
                                            const std::string& field_name);

            /**
             * @brief اعمال UpdateSpec روی سند — به Evaluator::Apply واگذار می‌شود
             */
            static rocksdb::Status ApplyUpdate(
                    const std::string& bson,
                    const nexora::query::UpdateSpec& spec,
                    std::string& updated_document);

            static std::string SerializeSchema(const SchemaDefinition& schema);
            static std::optional<SchemaDefinition> DeserializeSchema(const std::string& bytes);

            static std::string SerializeIndex(const IndexDefinition& idx);
            static std::optional<IndexDefinition> DeserializeIndex(const std::string& bytes);

            static std::string SerializeFk(const ForeignKeyDefinition& fk);
            static std::optional<ForeignKeyDefinition> DeserializeFk(const std::string& bytes);

            static std::string GenerateDocId();
            void ValidateFormatManifest() const;
            rocksdb::Status EnsureIndexFormatFence(); // Caller holds exclusive DDL lock.
        };

    } // namespace core
} // namespace nexora

#endif //NEXORADB_DOCENGINE_H
