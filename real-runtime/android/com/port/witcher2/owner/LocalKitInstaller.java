package com.port.witcher2.owner;

import java.io.*;
import java.nio.charset.StandardCharsets;
import java.nio.file.*;
import java.security.MessageDigest;
import java.util.*;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.zip.*;

/** Extracts only the app's bundled compiler/header kit, never arbitrary user ZIPs. */
public final class LocalKitInstaller {
    public static void install(InputStream archive, File destination, AtomicBoolean cancel) throws Exception {
        if(destination.exists())throw new IOException("Existing compiler kit preserved");
        File parent=destination.getParentFile(),staging=new File(parent,"compiler-kit-incomplete");
        if(staging.exists())throw new IOException("Incomplete compiler kit exists, preserved for explicit recovery");
        if(!staging.mkdirs())throw new IOException("Cannot create compiler kit directory");
        final String prefix=staging.getCanonicalPath()+File.separator;long total=0;int count=0;
        try {
            try(ZipInputStream zip=new ZipInputStream(archive)) {
                ZipEntry entry;byte[] bytes=new byte[65536];
                while((entry=zip.getNextEntry())!=null){
                    LocalBuildEngine.checkCancel(cancel);if(++count>50000)throw new IOException("Compiler kit file count exceeds limit");
                    File file=new File(staging,entry.getName());if(!file.getCanonicalPath().startsWith(prefix))throw new IOException("Compiler kit path rejected");
                    if(entry.isDirectory()){if(!file.isDirectory()&&!file.mkdirs())throw new IOException("Cannot create compiler kit folder");continue;}
                    if(file.exists())throw new IOException("Duplicate compiler kit entry");if(!file.getParentFile().isDirectory()&&!file.getParentFile().mkdirs())throw new IOException("Cannot create compiler kit parent");
                    try(OutputStream out=new FileOutputStream(file)){int n;while((n=zip.read(bytes))!=-1){LocalBuildEngine.checkCancel(cancel);total+=n;if(total>268435456L)throw new IOException("Compiler kit exceeds 256 MiB limit");if(staging.getUsableSpace()<268435456L)throw new IOException("Compiler kit stopped below 256 MiB free");out.write(bytes,0,n);}}
                }
            }
            if(!new File(staging,"kit-files.json").isFile()||!new File(staging,"plugin/plugin_shim.cpp").isFile())throw new IOException("Incomplete compiler kit contents");
            // Assets are inside the APK's verified signature. Per-file hashes support audit,
            // not independent trust of arbitrary archives.
            LocalBuildEngine.checkCancel(cancel);Files.move(staging.toPath(),destination.toPath(),StandardCopyOption.ATOMIC_MOVE);
        } catch(Exception error){removeOwnIncomplete(staging);throw error;}
    }
    private static void removeOwnIncomplete(File root)throws IOException{
        if(!root.getName().equals("compiler-kit-incomplete"))throw new IOException("Unexpected cleanup target");
        if(!root.exists())return;try(java.util.stream.Stream<Path> paths=Files.walk(root.toPath())){for(Path path:(Iterable<Path>)paths.sorted(Comparator.reverseOrder())::iterator)Files.delete(path);}
    }
}
