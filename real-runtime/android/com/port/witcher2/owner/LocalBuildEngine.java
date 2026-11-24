package com.port.witcher2.owner;

import java.io.*;
import java.nio.charset.StandardCharsets;
import java.nio.file.*;
import java.security.MessageDigest;
import java.util.*;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.regex.*;

/** Local-only build coordinator. All commands are argument arrays, never a shell.
 * One compiler process at a time. No original game files are modified.
 */
public final class LocalBuildEngine {
    public static final String INPUT_SHA256 = "7da90ffd5f2097c590d8bdd43530605c280259f22bc968aeacd72f812821ccb0";
    public interface Progress { void update(String stage); }
    public interface Runner { void run(List<String> arguments, Map<String,String> environment, File cwd, File log, AtomicBoolean cancel) throws Exception; }
    public static final class ProcessRunner implements Runner {
        public void run(List<String> arguments, Map<String,String> environment, File cwd, File log, AtomicBoolean cancel) throws Exception {
            checkCancel(cancel);
            ProcessBuilder builder = new ProcessBuilder(arguments).directory(cwd).redirectErrorStream(true).redirectOutput(ProcessBuilder.Redirect.appendTo(log));
            builder.environment().putAll(environment);
            Process child = builder.start();
            try {
                while (!child.waitFor(200,java.util.concurrent.TimeUnit.MILLISECONDS)) {
                    if (cancel.get()) { child.destroy(); if(!child.waitFor(2,java.util.concurrent.TimeUnit.SECONDS)) child.destroyForcibly(); throw new InterruptedIOException("Local build cancelled"); }
                }
                checkCancel(cancel);
                if (child.exitValue()!=0) throw new IOException("Local tool failed ("+child.exitValue()+"). See local build log.");
            } finally { if(child.isAlive()) child.destroyForcibly(); }
        }
    }
    private final File nativeDirectory, kit, work, input;
    private final Runner runner; private final Progress progress; private final AtomicBoolean cancel;
    public LocalBuildEngine(File nativeDirectory, File kit, File work, File input, Runner runner, Progress progress, AtomicBoolean cancel) {
        this.nativeDirectory=nativeDirectory;this.kit=kit;this.work=work;this.input=input;this.runner=runner;this.progress=progress;this.cancel=cancel;
    }
    static void checkCancel(AtomicBoolean cancel) throws InterruptedIOException { if(cancel.get()) throw new InterruptedIOException("Local build cancelled"); }
    public static String digest(File file) throws Exception {
        MessageDigest hash=MessageDigest.getInstance("SHA-256");try(InputStream in=new FileInputStream(file)){byte[] b=new byte[65536];int n;while((n=in.read(b))!=-1)hash.update(b,0,n);}
        StringBuilder s=new StringBuilder();for(byte b:hash.digest())s.append(String.format(Locale.ROOT,"%02x",b&255));return s.toString();
    }
    static String tomlPath(File file) { return file.getAbsolutePath().replace("\\","\\\\").replace("\"","\\\""); }
    static void write(File file,String text) throws IOException { Files.write(file.toPath(),text.getBytes(StandardCharsets.UTF_8)); }
    static final long[] HINTS={0x829C40C4L,0x829BF918L,0x829A6F04L,0x82A9EE48L,0x823B11E0L,0x829B3DD8L,0x829B3DC8L,0x829B3DB8L,0x829B3DA8L,0x823B1160L,0x829B3CF8L,0x829C3FACL,0x823B1258L,0x823B10E0L,0x82956D34L,0x82D7D668L,0x82D7D648L};
    public File build() throws Exception {
        checkCancel(cancel);
        if(!INPUT_SHA256.equals(digest(input)))throw new IOException("Exact XEX mismatch. No generation started.");
        if(!work.isDirectory()&&!work.mkdirs())throw new IOException("Cannot create private build directory");
        File result=new File(work,"libtw2_local_game.so"), marker=new File(work,"local-build.sha256");
        if(result.exists()||marker.exists())throw new IOException("Existing local build preserved. Explicit replacement is not supported yet.");
        if(work.getUsableSpace()<2147483648L)throw new IOException("At least 2 GiB free private build space is required for this experimental build, besides the game copy. Actual peak remains unmeasured.");
        File manifest=new File(work,"local.toml"),gen=new File(work,"generated"),objects=new File(work,"objects");
        if(!objects.isDirectory()&&!objects.mkdirs())throw new IOException("Cannot create object directory");
        String text="[project]\nname = \"tw2_probe\"\nsdk_version = \"0.10.0\"\ngame_root = \""+tomlPath(input.getParentFile())+"\"\n[entrypoint]\nout_directory_path = \"generated\"\nfile_path = \""+tomlPath(input)+"\"\n[entrypoint.functions]\n";
        for(long hint:HINTS)text+=String.format(Locale.ROOT,"\"0x%08X\" = {}\n",hint);write(manifest,text);
        File log=new File(work,"local-build.log");Map<String,String> env=new HashMap<>();env.put("LD_LIBRARY_PATH",nativeDirectory.getAbsolutePath());env.put("TMPDIR",work.getAbsolutePath());
        progress.update("Generating from exact local XEX. No game execution yet.");
        run(Arrays.asList(executable("libtw2_codegen_exec.so"),manifest.getAbsolutePath()),env,log);
        List<File> sources=partitionRegistration(gen,objects);
        List<String> base=new ArrayList<>(Arrays.asList(executable("libtw2_clang_exec.so"),"--target=aarch64-linux-android31","-std=c++23","-O0","-g0","-fPIC","-DANDROID","-DSPDLOG_FMT_EXTERNAL","--sysroot="+new File(kit,"sysroot"),"-resource-dir="+new File(kit,"clang/21")));
        for(String include:Arrays.asList("sysroot/include/c++/v1","sysroot/include/aarch64-linux-android","sdk/include","sdk/generated","sdk/fmt","sdk/spdlog","sdk/simde")){base.add("-isystem");base.add(new File(kit,include).getAbsolutePath());}
        base.add("-I"+gen.getAbsolutePath());base.add("-I"+new File(kit,"plugin").getAbsolutePath());
        File pch=new File(objects,"tw2.pch");List<String> command=new ArrayList<>(base);command.addAll(Arrays.asList("-x","c++-header",new File(gen,"tw2_probe_pch.h").getAbsolutePath(),"-o",pch.getAbsolutePath()));
        progress.update("Building shared headers, one process only. Not gameplay.");run(command,env,log);
        sources.add(new File(kit,"plugin/plugin_shim.cpp"));List<File> objectFiles=new ArrayList<>();int n=0;
        for(File source:sources){checkCancel(cancel);if(work.getUsableSpace()<268435456L)throw new IOException("Build stopped below 256 MiB free space");File object=new File(objects,source.getName()+".o");command=new ArrayList<>(base);command.addAll(Arrays.asList("-include-pch",pch.getAbsolutePath(),"-c",source.getAbsolutePath(),"-o",object.getAbsolutePath()));progress.update("Compiling "+(++n)+" / "+sources.size()+". Not gameplay.");run(command,env,log);objectFiles.add(object);}
        File pending=new File(work,"libtw2_local_game.pending");command=new ArrayList<>(Arrays.asList(executable("libtw2_lld_exec.so"),"-flavor","gnu","-shared","--no-undefined","-soname","libtw2_local_game.so",new File(kit,"sysroot/lib/crtbegin_so.o").getAbsolutePath()));for(File object:objectFiles)command.add(object.getAbsolutePath());
        command.addAll(Arrays.asList("-L"+nativeDirectory,"-lrexruntime","-lc++_shared",new File(kit,"clang/21/lib/linux/libclang_rt.builtins-aarch64-android.a").getAbsolutePath(),"-L"+new File(kit,"sysroot/lib"),new File(kit,"sysroot/lib/libunwind.a").getAbsolutePath(),"-lc","-lm","-ldl","-llog",new File(kit,"sysroot/lib/crtend_so.o").getAbsolutePath(),"-o",pending.getAbsolutePath()));
        progress.update("Linking private plugin with no unresolved symbols. Not gameplay.");run(command,env,log);checkCancel(cancel);verifyAarch64SharedObject(pending);
        String sha=digest(pending);if(!pending.setReadOnly())throw new IOException("Cannot protect completed local plugin");Files.move(pending.toPath(),result.toPath(),StandardCopyOption.ATOMIC_MOVE);write(marker,sha+"\n"+INPUT_SHA256+"\n");progress.update("Local build complete. Android loading and gameplay still need testing.");return result;
    }
    private String executable(String name) throws IOException {File file=new File(nativeDirectory,name);if(!file.isFile()||!file.canExecute())throw new IOException("Packaged native helper unavailable: "+name);return file.getAbsolutePath();}
    private void run(List<String> command,Map<String,String> env,File log)throws Exception{checkCancel(cancel);runner.run(command,env,work,log,cancel);}
    static void verifyAarch64SharedObject(File file)throws IOException{try(InputStream in=new FileInputStream(file)){byte[] h=new byte[20];if(in.read(h)!=20||h[0]!=127||h[1]!='E'||h[2]!='L'||h[3]!='F'||h[4]!=2||h[5]!=1||h[16]!=3||h[17]!=0||(h[18]&255)!=183||h[19]!=0)throw new IOException("Build output is not AArch64 shared ELF");}}
    public static void compilerSmoke(File nativeDir, File kit, File work, Runner runner, AtomicBoolean cancel) throws Exception {
        if(!work.isDirectory()&&!work.mkdirs())throw new IOException("Cannot create compiler smoke directory");
        File source=new File(work,"compiler-smoke.cpp"),object=new File(work,"compiler-smoke.o"),library=new File(work,"libtw2_compiler_smoke.so"),log=new File(work,"local-build.log");
        // Generated from this fixed app-owned test, never from game input.
        write(source,"#include <vector>\nextern \"C\" int Java_com_port_witcher2_owner_LocalBuildEngine_nativeCompilerSmoke(void*,void*) { std::vector<int> v(7,6);return v[0]*v.size(); }\n");
        Map<String,String> env=new HashMap<>();env.put("LD_LIBRARY_PATH",nativeDir.getAbsolutePath());env.put("TMPDIR",work.getAbsolutePath());
        List<String> command=new ArrayList<>(Arrays.asList(new File(nativeDir,"libtw2_clang_exec.so").getAbsolutePath(),"--target=aarch64-linux-android31","-std=c++23","-O0","-fPIC","--sysroot="+new File(kit,"sysroot"),"-resource-dir="+new File(kit,"clang/21"),"-isystem",new File(kit,"sysroot/include/c++/v1").getAbsolutePath(),"-isystem",new File(kit,"sysroot/include/aarch64-linux-android").getAbsolutePath(),"-c",source.getAbsolutePath(),"-o",object.getAbsolutePath()));
        runner.run(command,env,work,log,cancel);checkCancel(cancel);
        command=new ArrayList<>(Arrays.asList(new File(nativeDir,"libtw2_lld_exec.so").getAbsolutePath(),"-flavor","gnu","-shared","--no-undefined",new File(kit,"sysroot/lib/crtbegin_so.o").getAbsolutePath(),object.getAbsolutePath(),"-L"+nativeDir,"-lc++_shared",new File(kit,"clang/21/lib/linux/libclang_rt.builtins-aarch64-android.a").getAbsolutePath(),"-L"+new File(kit,"sysroot/lib"),new File(kit,"sysroot/lib/libunwind.a").getAbsolutePath(),"-lc","-lm","-ldl",new File(kit,"sysroot/lib/crtend_so.o").getAbsolutePath(),"-o",library.getAbsolutePath()));
        runner.run(command,env,work,log,cancel);checkCancel(cancel);verifyAarch64SharedObject(library);
        if(!library.setReadOnly())throw new IOException("Cannot protect compiler smoke output");
        try{System.load(library.getAbsolutePath());if(nativeCompilerSmoke()!=42)throw new IOException("Compiler smoke native result mismatch");}
        catch(LinkageError error){throw new IOException("Compiler smoke load failed: "+error.getMessage(),error);}
    }
    private static native int nativeCompilerSmoke();
    static List<File> partitionRegistration(File gen,File objects)throws Exception{
        List<File> sources=new ArrayList<>();sources.add(new File(gen,"tw2_probe_init.cpp"));for(int i=0;i<269;i++)sources.add(new File(gen,"tw2_probe_recomp."+i+".cpp"));for(File file:sources)if(!file.isFile())throw new IOException("Generated partition set differs, refusing build");
        String register=new String(Files.readAllBytes(new File(gen,"tw2_probe_register.cpp").toPath()),StandardCharsets.UTF_8);Matcher pairs=Pattern.compile("registrar->SetFunction\\((0x[0-9A-F]+), (\\w+)\\);").matcher(register);List<String[]> entries=new ArrayList<>();while(pairs.find())entries.add(new String[]{pairs.group(1),pairs.group(2)});if(entries.size()!=119739)throw new IOException("Generated registration count differs, refusing build");
        String dispatch="#include <rex/system/function_dispatcher.h>\n";List<String> names=new ArrayList<>();
        for(int start=0;start<entries.size();start+=2000){String name="tw2_local_register_"+names.size();names.add(name);StringBuilder chunk=new StringBuilder("#include \"tw2_probe_pch.h\"\n#include <rex/system/function_dispatcher.h>\n");List<String[]> group=entries.subList(start,Math.min(entries.size(),start+2000));for(String[] e:group)chunk.append("DECLARE_REX_FUNC(").append(e[1]).append(");\n");chunk.append("void ").append(name).append("(rex::runtime::IModuleRegistrar* registrar) {\n");for(String[]e:group)chunk.append("registrar->SetFunction(").append(e[0]).append(", ").append(e[1]).append(");\n");chunk.append("}\n");File file=new File(objects,name+".cpp");write(file,chunk.toString());sources.add(file);dispatch+="void "+name+"(rex::runtime::IModuleRegistrar*);\n";}
        dispatch+="void tw2_probe_RegisterFunctions(rex::runtime::IModuleRegistrar* registrar) {\n";for(String name:names)dispatch+=name+"(registrar);\n";dispatch+="}\n";File file=new File(objects,"tw2_local_register_dispatch.cpp");write(file,dispatch);sources.add(file);return sources;
    }
}
