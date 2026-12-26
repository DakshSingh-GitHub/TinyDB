package io.tinydb.server;

import javax.net.ssl.KeyManagerFactory;
import javax.net.ssl.SSLContext;
import java.io.ByteArrayInputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.security.GeneralSecurityException;
import java.security.KeyFactory;
import java.security.KeyStore;
import java.security.NoSuchAlgorithmException;
import java.security.PrivateKey;
import java.security.cert.Certificate;
import java.security.cert.CertificateFactory;
import java.security.cert.X509Certificate;
import java.security.spec.InvalidKeySpecException;
import java.security.spec.PKCS8EncodedKeySpec;
import java.util.ArrayList;
import java.util.Base64;
import java.util.Collection;
import java.util.List;
import java.util.Objects;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

/**
 * Zero-dependency factory for TLS 1.3 {@link SSLContext} instances loaded from PEM files
 * (X.509 certificate chain + unencrypted PKCS#8 private key).
 */
public final class TlsContextFactory {

    private static final Pattern CERT_BLOCK = Pattern.compile(
            "-----BEGIN CERTIFICATE-----(.*?)-----END CERTIFICATE-----",
            Pattern.DOTALL);

    private static final Pattern PKCS8_KEY_BLOCK = Pattern.compile(
            "-----BEGIN PRIVATE KEY-----(.*?)-----END PRIVATE KEY-----",
            Pattern.DOTALL);

    private TlsContextFactory() {
    }

    /**
     * Loads an X.509 certificate chain PEM and an unencrypted PKCS#8 private key PEM
     * (RSA, EC, or EdDSA) using only standard JDK {@code java.security} APIs.
     */
    public static SSLContext createServerContext(Path certPemPath, Path keyPemPath)
            throws GeneralSecurityException, IOException {
        Objects.requireNonNull(certPemPath, "certPemPath must not be null");
        Objects.requireNonNull(keyPemPath, "keyPemPath must not be null");

        String certPem = Files.readString(certPemPath, StandardCharsets.UTF_8);
        String keyPem = Files.readString(keyPemPath, StandardCharsets.UTF_8);

        List<X509Certificate> certChain = loadCertificates(certPem, certPemPath);
        if (certChain.isEmpty()) {
            throw new GeneralSecurityException("No X.509 certificates found in " + certPemPath);
        }
        // Fail fast if the leaf certificate is expired or not yet valid.
        certChain.get(0).checkValidity();

        PrivateKey privateKey = loadPkcs8PrivateKey(keyPem, keyPemPath);

        char[] emptyPass = new char[0];
        KeyStore keyStore = KeyStore.getInstance("PKCS12");
        keyStore.load(null, emptyPass);
        keyStore.setKeyEntry("tinydb-tls", privateKey, emptyPass, certChain.toArray(Certificate[]::new));

        KeyManagerFactory kmf = KeyManagerFactory.getInstance(KeyManagerFactory.getDefaultAlgorithm());
        kmf.init(keyStore, emptyPass);

        SSLContext sslContext = SSLContext.getInstance("TLSv1.3");
        sslContext.init(kmf.getKeyManagers(), null, null);
        return sslContext;
    }

    private static List<X509Certificate> loadCertificates(String pem, Path sourcePath)
            throws GeneralSecurityException {
        CertificateFactory cf = CertificateFactory.getInstance("X.509");
        List<X509Certificate> certs = new ArrayList<>();
        Matcher matcher = CERT_BLOCK.matcher(pem);
        while (matcher.find()) {
            String base64Body = stripWhitespace(matcher.group(1));
            byte[] der;
            try {
                der = Base64.getDecoder().decode(base64Body);
            } catch (IllegalArgumentException e) {
                throw new GeneralSecurityException("Invalid base64 in certificate PEM " + sourcePath, e);
            }
            Collection<? extends Certificate> parsed = cf.generateCertificates(new ByteArrayInputStream(der));
            for (Certificate cert : parsed) {
                if (cert instanceof X509Certificate x509) {
                    certs.add(x509);
                }
            }
        }
        return certs;
    }

    private static PrivateKey loadPkcs8PrivateKey(String pem, Path sourcePath)
            throws GeneralSecurityException {
        Matcher matcher = PKCS8_KEY_BLOCK.matcher(pem);
        if (!matcher.find()) {
            throw new GeneralSecurityException(
                    "Expected unencrypted PKCS#8 'BEGIN PRIVATE KEY' PEM block in " + sourcePath);
        }
        String base64Body = stripWhitespace(matcher.group(1));
        byte[] der;
        try {
            der = Base64.getDecoder().decode(base64Body);
        } catch (IllegalArgumentException e) {
            throw new GeneralSecurityException("Invalid base64 in private key PEM " + sourcePath, e);
        }

        PKCS8EncodedKeySpec spec = new PKCS8EncodedKeySpec(der);
        GeneralSecurityException lastError = null;
        for (String alg : new String[]{"RSA", "EC", "Ed25519", "Ed448"}) {
            try {
                return KeyFactory.getInstance(alg).generatePrivate(spec);
            } catch (NoSuchAlgorithmException | InvalidKeySpecException e) {
                lastError = e;
            }
        }
        throw new GeneralSecurityException(
                "Unsupported or invalid PKCS#8 private key in " + sourcePath, lastError);
    }

    private static String stripWhitespace(String s) {
        return s.replaceAll("\\s+", "");
    }
}
