package com.port.witcher2.owner;

import java.io.InputStream;
import java.security.MessageDigest;
import java.util.Locale;
import java.util.function.BooleanSupplier;

/** Pure Java checks shared by preflight and copied-file verification. */
final class ImportChecks {
    static final String EXACT_HASH = "7da90ffd5f2097c590d8bdd43530605c280259f22bc968aeacd72f812821ccb0";
    static void checkCancelled(BooleanSupplier cancelled) {
        if (cancelled.getAsBoolean() || Thread.currentThread().isInterrupted())
            throw new IllegalStateException("Import cancelled");
    }
    static void checkName(String name) {
        if (name == null || name.isEmpty() || name.equals(".") || name.equals("..") || name.indexOf('/') >= 0 || name.indexOf('\\') >= 0 || name.indexOf('\0') >= 0)
            throw new IllegalStateException("Unsafe local filename");
        if (name.equals(".import-complete")) throw new IllegalStateException("Reserved import marker in selected folder");
    }
    static String hash(InputStream input, BooleanSupplier cancelled) throws Exception {
        if (input == null) throw new IllegalStateException("Cannot open source XEX");
        MessageDigest digest = MessageDigest.getInstance("SHA-256");
        byte[] buffer = new byte[65536]; int count;
        while (true) {
            checkCancelled(cancelled);
            count = input.read(buffer);
            if (count == -1) break;
            digest.update(buffer, 0, count);
        }
        checkCancelled(cancelled);
        StringBuilder result = new StringBuilder();
        for (byte value : digest.digest()) result.append(String.format(Locale.ROOT,"%02x",value & 255));
        return result.toString();
    }
    private ImportChecks() {}
}
