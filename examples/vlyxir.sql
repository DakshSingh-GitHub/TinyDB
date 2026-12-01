-- Vlyxir Platform Sample Database & Queries for TinyDB
-- Adapted from the PostgreSQL/Supabase schema to TinyDB-supported types & SQL.
-- Run with:
--   ./build/release/tinydb --db vlyxir.db < examples/vlyxir.sql

-- ============================================================================
-- 1. Schema (DDL) & Indexes
-- ============================================================================

CREATE TABLE IF NOT EXISTS profiles (
    id VARCHAR(64) PRIMARY KEY,
    full_name VARCHAR(128) NOT NULL,
    username VARCHAR(64) NOT NULL,
    email VARCHAR(128) NOT NULL,
    country VARCHAR(64),
    plan VARCHAR(32) NOT NULL,
    visibility VARCHAR(32) NOT NULL,
    total_score INT NOT NULL,
    role VARCHAR(32) NOT NULL
);

CREATE UNIQUE INDEX idx_profiles_username ON profiles (username);
CREATE UNIQUE INDEX idx_profiles_email ON profiles (email);
CREATE INDEX idx_profiles_score ON profiles (total_score);

CREATE TABLE IF NOT EXISTS user_tiers (
    user_id VARCHAR(64) PRIMARY KEY,
    tier INT NOT NULL,
    updated_at VARCHAR(32) NOT NULL
);

CREATE TABLE IF NOT EXISTS submissions (
    id VARCHAR(64) PRIMARY KEY,
    user_id VARCHAR(64) NOT NULL,
    problem_id VARCHAR(64) NOT NULL,
    problem_title VARCHAR(128) NOT NULL,
    final_status VARCHAR(32) NOT NULL,
    passed INT NOT NULL,
    total INT NOT NULL,
    total_duration DOUBLE NOT NULL,
    created_at VARCHAR(32) NOT NULL
);

CREATE INDEX idx_submissions_user ON submissions (user_id);
CREATE INDEX idx_submissions_status ON submissions (final_status);

CREATE TABLE IF NOT EXISTS forum_channels (
    id VARCHAR(64) PRIMARY KEY,
    name VARCHAR(64) NOT NULL,
    slug VARCHAR(64) NOT NULL,
    description VARCHAR(256),
    is_starred BOOL NOT NULL
);

CREATE UNIQUE INDEX idx_channels_slug ON forum_channels (slug);

CREATE TABLE IF NOT EXISTS forum_posts (
    id VARCHAR(64) PRIMARY KEY,
    channel_id VARCHAR(64) NOT NULL,
    author_id VARCHAR(64) NOT NULL,
    author_username VARCHAR(64) NOT NULL,
    title VARCHAR(160) NOT NULL,
    upvotes INT NOT NULL,
    read_time_minutes INT NOT NULL,
    is_pinned BOOL NOT NULL,
    referenced_problem_id VARCHAR(64)
);

CREATE INDEX idx_posts_upvotes ON forum_posts (upvotes);

CREATE TABLE IF NOT EXISTS duel_sessions (
    id VARCHAR(64) PRIMARY KEY,
    problem_id VARCHAR(64) NOT NULL,
    creator_id VARCHAR(64) NOT NULL,
    opponent_id VARCHAR(64),
    status VARCHAR(32) NOT NULL,
    winner_id VARCHAR(64)
);

CREATE INDEX idx_duels_status ON duel_sessions (status);

-- ============================================================================
-- 2. Seed Data (DML)
-- ============================================================================

INSERT INTO profiles VALUES
    ('usr-001', 'Daksh Singh', 'daksh', 'daksh@vlyxir.dev', 'IN', 'pro', 'public', 2450, 'admin'),
    ('usr-002', 'Aarav Mehta', 'aarav_m', 'aarav@vlyxir.dev', 'IN', 'free', 'public', 1920, 'user'),
    ('usr-003', 'Elena Vance', 'elena_v', 'elena@vlyxir.dev', 'US', 'pro', 'public', 2780, 'user'),
    ('usr-004', 'Kenji Sato', 'kenji_s', 'kenji@vlyxir.dev', 'JP', 'free', 'private', 1540, 'user');

INSERT INTO user_tiers VALUES
    ('usr-001', 3, '2026-12-01T10:00:00Z'),
    ('usr-002', 2, '2026-12-01T10:05:00Z'),
    ('usr-003', 3, '2026-12-01T10:10:00Z'),
    ('usr-004', 1, '2026-12-01T10:15:00Z');

INSERT INTO submissions VALUES
    ('sub-101', 'usr-001', 'two-sum', 'Two Sum', 'Accepted', 55, 55, 12.4, '2026-12-01T11:00:00Z'),
    ('sub-102', 'usr-002', 'two-sum', 'Two Sum', 'Wrong Answer', 42, 55, 18.9, '2026-12-01T11:02:00Z'),
    ('sub-103', 'usr-003', 'lru-cache', 'LRU Cache', 'Accepted', 24, 24, 41.2, '2026-12-01T11:05:00Z'),
    ('sub-104', 'usr-001', 'merge-k-lists', 'Merge K Sorted Lists', 'Accepted', 133, 133, 64.7, '2026-12-01T11:10:00Z'),
    ('sub-105', 'usr-004', 'lru-cache', 'LRU Cache', 'Time Limit Exceeded', 19, 24, 2000.0, '2026-12-01T11:12:00Z');

INSERT INTO forum_channels VALUES
    ('chn-1', 'Algorithms & DS', 'algorithms', 'Discuss optimal solutions and complexity', true),
    ('chn-2', 'System Design', 'system-design', 'Distributed systems and database internals', true),
    ('chn-3', 'General', 'general', 'Community announcements and feedback', false);

INSERT INTO forum_posts VALUES
    ('post-1', 'chn-1', 'usr-003', 'elena_v', 'O(1) LRU Cache with Doubly Linked List', 48, 5, true, 'lru-cache'),
    ('post-2', 'chn-2', 'usr-001', 'daksh', 'Building a B+ Tree & ARIES WAL from Scratch', 72, 8, true, NULL),
    ('post-3', 'chn-1', 'usr-002', 'aarav_m', 'Why my Two Sum hash map timed out?', 9, 2, false, 'two-sum');

INSERT INTO duel_sessions VALUES
    ('duel-1', 'two-sum', 'usr-001', 'usr-002', 'completed', 'usr-001'),
    ('duel-2', 'lru-cache', 'usr-003', 'usr-004', 'active', NULL);

-- ============================================================================
-- 3. Sample Queries
-- ============================================================================

-- Public leaderboard (uses B+ Tree index on total_score)
SELECT username, country, plan, total_score
FROM profiles
WHERE visibility = 'public' AND total_score >= 1800
ORDER BY total_score DESC
LIMIT 10;

-- Accepted submissions with pass percentage and runtime
SELECT id, user_id, problem_title, (passed * 100) / total AS pass_pct, total_duration
FROM submissions
WHERE final_status = 'Accepted'
ORDER BY total_duration ASC;

-- Popular forum posts (uses index on upvotes)
SELECT id, author_username, title, upvotes, is_pinned
FROM forum_posts
WHERE upvotes >= 20
ORDER BY upvotes DESC;

-- Active duels awaiting a winner
SELECT id, problem_id, creator_id, opponent_id, status
FROM duel_sessions
WHERE status = 'active' AND winner_id IS NULL;

-- ============================================================================
-- 4. Transaction Demo (Award Duel Points)
-- ============================================================================

BEGIN;
UPDATE profiles SET total_score = total_score + 150 WHERE id = 'usr-003';
UPDATE duel_sessions SET status = 'completed', winner_id = 'usr-003' WHERE id = 'duel-2';
COMMIT;

-- Verify updated score & duel status
SELECT username, total_score FROM profiles WHERE id = 'usr-003';
SELECT id, status, winner_id FROM duel_sessions WHERE id = 'duel-2';

.tables
.stats
.exit
