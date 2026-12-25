package io.tinydb.server;

import javax.crypto.SecretKeyFactory;
import javax.crypto.spec.PBEKeySpec;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.nio.file.StandardOpenOption;
import java.nio.file.attribute.PosixFilePermission;
import java.security.GeneralSecurityException;
import java.security.MessageDigest;
import java.security.SecureRandom;
import java.util.ArrayList;
import java.util.EnumSet;
import java.util.HexFormat;
import java.util.List;
import java.util.Locale;
import java.util.Optional;
import java.util.Set;

/**
 * Portable PBKDF2-HMAC-SHA256 credential store compatible with C++ {@code tinydb::auth}
 * ({@code $TINYDB_AUTH_DIR/master.auth}, default {@code ~/.tinydb/master.auth}).
 */
final class MasterAuthStore {

    static final String MASTER_USERNAME = "tdb";
    private static final int PBKDF2_ITERATIONS = 100_000;
    private static final int SALT_BYTES = 16;
    private static final int DK_BYTES = 32;
    private static final SecureRandom RNG = new SecureRandom();
    private static final HexFormat HEX = HexFormat.of();

    private MasterAuthStore() {
    }

    static Path resolveAuthDir() {
        String envDir = System.getenv("TINYDB_AUTH_DIR");
        if (envDir != null && !envDir.isBlank()) {
            return Path.of(envDir).toAbsolutePath().normalize();
        }
        String propDir = System.getProperty("tinydb.auth.dir");
        if (propDir != null && !propDir.isBlank()) {
            return Path.of(propDir).toAbsolutePath().normalize();
        }
        String home = System.getProperty("user.home");
        if (home != null && !home.isBlank()) {
            return Path.of(home, ".tinydb").toAbsolutePath().normalize();
        }
        return Path.of(".tinydb").toAbsolutePath().normalize();
    }

    static Path masterAuthPath() {
        return resolveAuthDir().resolve("master.auth");
    }

    static synchronized AuthResult upsertParentUser(String username, String password, String role) {
        if (username == null || username.isBlank()) {
            return AuthResult.failure("Username cannot be empty");
        }
        String trimmedUser = username.trim();
        for (int i = 0; i < trimmedUser.length(); i++) {
            char c = trimmedUser.charAt(i);
            if (Character.isWhitespace(c) || c == ':') {
                return AuthResult.failure("Username cannot contain whitespace or ':'");
            }
        }
        if (MASTER_USERNAME.equals(trimmedUser)) {
            return AuthResult.failure("Cannot overwrite master user 'tdb' via Create User");
        }
        if (password == null || password.isEmpty()) {
            return AuthResult.failure("Password cannot be empty");
        }
        Optional<String> normRole = normalizeRole(role == null ? "" : role);
        if (normRole.isEmpty() || "parent_superuser".equals(normRole.get())) {
            return AuthResult.failure("Role must be admin, editor, or viewer");
        }

        Path authFile = masterAuthPath();
        if (!Files.isRegularFile(authFile)) {
            return AuthResult.failure("Master auth file does not exist; initialize 'tdb' first");
        }

        try {
            String hash = hashPassword(password);
            String newEntry = trimmedUser + ":" + hash + ":" + normRole.get();
            List<String> lines = Files.readAllLines(authFile, StandardCharsets.UTF_8);
            List<String> updated = new ArrayList<>();
            boolean replaced = false;
            for (String raw : lines) {
                String line = raw.trim();
                if (line.isEmpty()) {
                    continue;
                }
                int colon = line.indexOf(':');
                String existingUser = (colon >= 0) ? line.substring(0, colon) : MASTER_USERNAME;
                if (existingUser.equals(trimmedUser)) {
                    updated.add(newEntry);
                    replaced = true;
                } else {
                    updated.add(line);
                }
            }
            if (!replaced) {
                updated.add(newEntry);
            }
            String payload = String.join("\n", updated) + "\n";
            writeAuthFileAtomically(authFile, payload);
            return AuthResult.success(normRole.get());
        } catch (IOException | GeneralSecurityException e) {
            return AuthResult.failure("Failed to update master.auth: " + e.getMessage());
        }
    }

    record AuthResult(boolean ok, String role, String errorMessage) {
        static AuthResult success(String role) {
            return new AuthResult(true, role, "");
        }

        static AuthResult failure(String message) {
            return new AuthResult(false, "", message);
        }
    }

    static synchronized AuthResult authenticateOrInitialize(String username, String password) {
        if (username == null || username.isBlank()) {
            return AuthResult.failure("Username cannot be empty");
        }
        if (password == null || password.isEmpty()) {
            return AuthResult.failure("Password cannot be empty");
        }

        Path authFile = masterAuthPath();
        if (!Files.isRegularFile(authFile)) {
            if (!MASTER_USERNAME.equals(username)) {
                return AuthResult.failure("Master user 'tdb' must be initialized on first login");
            }
            try {
                initializeMasterUser(authFile, password);
                return AuthResult.success("parent_superuser");
            } catch (IOException | GeneralSecurityException e) {
                return AuthResult.failure("Failed to initialize master.auth: " + e.getMessage());
            }
        }

        try {
            List<String> lines = Files.readAllLines(authFile, StandardCharsets.UTF_8);
            boolean anyLine = false;
            for (String raw : lines) {
                String line = raw.trim();
                if (line.isEmpty()) {
                    continue;
                }
                anyLine = true;

                String entryUser = MASTER_USERNAME;
                String hashStr = line;
                String entryRole = "parent_superuser";

                int c1 = line.indexOf(':');
                if (c1 >= 0) {
                    entryUser = line.substring(0, c1);
                    String rest = line.substring(c1 + 1);
                    int c2 = rest.indexOf(':');
                    if (c2 < 0) {
                        hashStr = rest;
                        if (!MASTER_USERNAME.equals(entryUser)) {
                            continue;
                        }
                    } else {
                        hashStr = rest.substring(0, c2);
                        Optional<String> role = normalizeRole(rest.substring(c2 + 1));
                        if (role.isEmpty()) {
                            continue;
                        }
                        entryRole = role.get();
                    }
                } else if (!MASTER_USERNAME.equals(username)) {
                    continue;
                }

                if (!entryUser.equals(username)) {
                    continue;
                }
                if (verifyPassword(password, hashStr)) {
                    return AuthResult.success(entryRole);
                }
                return AuthResult.failure("Invalid username or password");
            }

            if (!anyLine) {
                if (MASTER_USERNAME.equals(username)) {
                    initializeMasterUser(authFile, password);
                    return AuthResult.success("parent_superuser");
                }
                return AuthResult.failure("Master auth file is empty");
            }
            // Constant-time mitigation against username enumeration.
            verifyPassword(password,
                    "pbkdf2_sha256$100000$000102030405060708090a0b0c0d0e0f$"
                            + "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f");
            return AuthResult.failure("Invalid username or password");
        } catch (IOException | GeneralSecurityException e) {
            return AuthResult.failure("Failed to verify credentials: " + e.getMessage());
        }
    }

    private static void writeAuthFileAtomically(Path authFile, String content) throws IOException {
        Path dir = authFile.getParent();
        if (dir != null) {
            Files.createDirectories(dir);
            setPosixPermissionsQuietly(dir, EnumSet.of(
                    PosixFilePermission.OWNER_READ,
                    PosixFilePermission.OWNER_WRITE,
                    PosixFilePermission.OWNER_EXECUTE
            ));
        }
        Path tmp = Files.createTempFile(dir != null ? dir : Path.of("."), "master.auth.", ".tmp");
        try {
            setPosixPermissionsQuietly(tmp, EnumSet.of(
                    PosixFilePermission.OWNER_READ,
                    PosixFilePermission.OWNER_WRITE
            ));
            Files.writeString(tmp, content, StandardCharsets.UTF_8,
                    StandardOpenOption.TRUNCATE_EXISTING, StandardOpenOption.WRITE);
            try {
                Files.move(tmp, authFile, StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING);
            } catch (IOException e) {
                Files.move(tmp, authFile, StandardCopyOption.REPLACE_EXISTING);
            }
            setPosixPermissionsQuietly(authFile, EnumSet.of(
                    PosixFilePermission.OWNER_READ,
                    PosixFilePermission.OWNER_WRITE
            ));
        } catch (IOException e) {
            Files.deleteIfExists(tmp);
            throw e;
        }
    }

    private static void initializeMasterUser(Path authFile, String password)
            throws IOException, GeneralSecurityException {
        String hash = hashPassword(password);
        String content = MASTER_USERNAME + ":" + hash + "\n";
        writeAuthFileAtomically(authFile, content);
    }

    static String hashPassword(String password) throws GeneralSecurityException {
        byte[] salt = new byte[SALT_BYTES];
        RNG.nextBytes(salt);
        byte[] dk = pbkdf2(password, salt, PBKDF2_ITERATIONS, DK_BYTES);
        return "pbkdf2_sha256$" + PBKDF2_ITERATIONS + "$" + HEX.formatHex(salt) + "$" + HEX.formatHex(dk);
    }

    static boolean verifyPassword(String password, String storedHash) throws GeneralSecurityException {
        if (password == null || password.isEmpty() || storedHash == null) {
            return false;
        }
        String[] parts = storedHash.split("\\$");
        if (parts.length != 4 || !"pbkdf2_sha256".equals(parts[0])) {
            return false;
        }
        int iterations;
        try {
            iterations = Integer.parseInt(parts[1]);
        } catch (NumberFormatException e) {
            return false;
        }
        if (iterations <= 0) {
            return false;
        }
        byte[] salt;
        byte[] expectedDk;
        try {
            salt = HEX.parseHex(parts[2]);
            expectedDk = HEX.parseHex(parts[3]);
        } catch (IllegalArgumentException e) {
            return false;
        }
        if (expectedDk.length == 0) {
            return false;
        }
        byte[] computed = pbkdf2(password, salt, iterations, expectedDk.length);
        return MessageDigest.isEqual(computed, expectedDk);
    }

    private static byte[] pbkdf2(String password, byte[] salt, int iterations, int dkBytes)
            throws GeneralSecurityException {
        PBEKeySpec spec = new PBEKeySpec(password.toCharArray(), salt, iterations, dkBytes * 8);
        try {
            SecretKeyFactory skf = SecretKeyFactory.getInstance("PBKDF2WithHmacSHA256");
            return skf.generateSecret(spec).getEncoded();
        } finally {
            spec.clearPassword();
        }
    }

    private static Optional<String> normalizeRole(String raw) {
        String lower = raw.trim().toLowerCase(Locale.ROOT);
        return switch (lower) {
            case "admin", "editor", "viewer", "parent_superuser" -> Optional.of(lower);
            default -> Optional.empty();
        };
    }

    private static void setPosixPermissionsQuietly(Path path, Set<PosixFilePermission> perms) {
        try {
            Files.setPosixFilePermissions(path, perms);
        } catch (UnsupportedOperationException | IOException ignored) {
            // Non-POSIX filesystem.
        }
    }

    @SuppressWarnings("unused")
    private static List<String> unusedHelperGuard() {
        return new ArrayList<>();
    }
}
