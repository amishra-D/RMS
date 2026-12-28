-- ClickHouse Cold-Path Schema for RMS LiveTrades (Ophix Services Zone / i-dwh)
-- Uses ReplacingMergeTree(seq_no) so replayed / overlapping batches deduplicate safely.
-- Prices are stored losslessly as Decimal64(6) matching SQL Server numeric(20,6) / Px6.

CREATE DATABASE IF NOT EXISTS rms;

CREATE TABLE IF NOT EXISTS rms.live_trades (
    in_id             Int64,
    seq_no            UInt64,
    trade_date        Date,
    sql_date_time     Int64,
    date_time         Int64,

    trade_num         String,
    order_num         String,
    main_trade_id     Int32,
    custom_id         Nullable(Int32),

    user_id           LowCardinality(String),
    account_code      LowCardinality(String),
    terminal_id       LowCardinality(String),
    ctcl_id           LowCardinality(String),
    algo_id           LowCardinality(String),
    member_code       LowCardinality(String),

    scrip_code        LowCardinality(String),
    exchange          LowCardinality(String),
    opt_type          UInt8,        -- 0=XX, 1=CE, 2=PE
    buy_sell_flag     UInt8,        -- 0=Sell, 1=Buy
    expiry_date       Int32,        -- YYYYMMDD (0=NULL)
    strike_price      Decimal64(6),
    scrip_description LowCardinality(String),
    security_type     LowCardinality(String),

    trade_qty         Int32,
    pending_qty       Int32,
    trade_price       Decimal64(6),
    reference_text    LowCardinality(String),
    null_mask         UInt32
)
ENGINE = ReplacingMergeTree(seq_no)
PARTITION BY toYYYYMM(trade_date)
ORDER BY (exchange, account_code, user_id, date_time, in_id)
SETTINGS index_granularity = 8192;
