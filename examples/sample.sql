-- TinyDB Sample SQL Script
-- Run with: ./cmake-build-debug/tinydb --db sample.db < examples/sample.sql

CREATE TABLE IF NOT EXISTS products (
    id INT PRIMARY KEY,
    name VARCHAR(64) NOT NULL,
    category VARCHAR(32),
    price DOUBLE NOT NULL,
    in_stock BOOL
);

CREATE INDEX idx_products_price ON products (price);

INSERT INTO products VALUES
    (1, 'Mechanical Keyboard', 'Peripherals', 129.99, true),
    (2, '4K Monitor', 'Displays', 399.50, true),
    (3, 'USB-C Hub', 'Accessories', 45.00, true),
    (4, 'NVMe SSD 2TB', 'Storage', 159.00, false),
    (5, 'Ergonomic Mouse', 'Peripherals', 79.95, true);

-- Query using B+ Tree range index on price
SELECT id, name, price
FROM products
WHERE price >= 50.0 AND price <= 200.0 AND in_stock = true
ORDER BY price ASC;

-- Transactional update and rollback demo
BEGIN;
UPDATE products SET price = price * 0.9 WHERE category = 'Peripherals';
SELECT id, name, price FROM products WHERE category = 'Peripherals';
ROLLBACK;

-- Confirm original prices remain intact
SELECT id, name, price FROM products WHERE category = 'Peripherals' ORDER BY id ASC;
.stats
.exit
