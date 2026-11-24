package com.port.witcher2.owner;

import java.io.*;
import java.nio.charset.StandardCharsets;
import java.nio.file.*;
import java.util.*;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.regex.*;

/** Additive owner-local repair. Never replaces completed import or baseline plugin. */
public final class LocalRepairEngine {
    public static boolean ready(File local) {
        File marker=new File(local,"repair-tables-v2/repair.sha256");
        if(!new File(local,"repair-tables-v2/libtw2_local_repair.so").isFile()||!marker.isFile())return false;
        try{return Files.readAllLines(marker.toPath(),StandardCharsets.UTF_8).contains(SET_ID);}catch(IOException e){return false;}
    }
    /** Finishes or undoes an interrupted swap. A completed v5 build directory is committed; otherwise the preserved v4 copy is restored. */
    static void recover(File local)throws IOException{
        File live=new File(local,"repair-tables-v2"),work=new File(local,"repair-tables-v5-build"),backup=new File(local,"repair-tables-v2.v4-backup");
        if(live.exists())return;
        File marker=new File(work,"repair.sha256");
        boolean complete=new File(work,"libtw2_local_repair.so").isFile()&&marker.isFile()&&Files.readAllLines(marker.toPath(),StandardCharsets.UTF_8).contains(SET_ID);
        if(complete)Files.move(work.toPath(),live.toPath(),StandardCopyOption.ATOMIC_MOVE);
        else if(backup.isDirectory())Files.move(backup.toPath(),live.toPath(),StandardCopyOption.ATOMIC_MOVE);
    }
    static final String SET_ID="tw2-repair-set-v5-118";
    /** v4 hint (0x82AEF198), 18 additional methods, and 5 labels v4 registered that the new hints would otherwise absorb. */
    static final long[] EXTRA_HINTS={0x82AEF198L,0x82466160L,0x826C3160L,0x826C3188L,0x826C31B0L,0x82681140L,0x8289AEF0L,0x8299FCF0L,0x82AE4FB8L,0x82B56CE0L,0x82D78B70L,0x82D7EA00L,0x82D7EA50L,0x82D91730L,0x823505A8L,0x82EB6CD8L,0x82874CB4L,0x82C22534L,0x82C228F4L,
        0x82466180L,0x8299FD0CL,0x82AE4FCCL,0x82B56D2CL,0x82D9175CL};
    static String extract(String unit) throws IOException {
        Matcher m=Pattern.compile("(?m)^DEFINE_REX_FUNC\\(sub_82F71680\\) \\{\\n.*?^\\}",Pattern.DOTALL|Pattern.MULTILINE).matcher(unit);
        if(!m.find())throw new IOException("Exact repair function was not generated");
        String body=m.group();if(m.find())throw new IOException("Duplicate repair function");
        return "#include \"tw2_probe_pch.h\"\n"+body+"\n";
    }
    public static void build(File nativeDir,File kit,File local,File input,LocalBuildEngine.Runner runner,LocalBuildEngine.Progress progress,AtomicBoolean cancel)throws Exception {
        LocalBuildEngine.checkCancel(cancel);
        if(!LocalBuildEngine.INPUT_SHA256.equals(LocalBuildEngine.digest(input)))throw new IOException("Exact XEX mismatch; existing state preserved");
        File base=new File(local,"libtw2_local_game.so"),baseMarker=new File(local,"local-build.sha256");
        List<String> marker=Files.readAllLines(baseMarker.toPath(),StandardCharsets.UTF_8);
        String baseHash=LocalBuildEngine.digest(base);
        if(marker.size()<2||!baseHash.equals(marker.get(0))||!LocalBuildEngine.INPUT_SHA256.equals(marker.get(1)))throw new IOException("Existing plugin verification failed");
        File work=new File(local,"repair-tables-v5-build"),live=new File(local,"repair-tables-v2");
        if(ready(local))return;
        recover(local);
        if(ready(local))return;
        if(work.exists())throw new IOException("Previous v5 build directory exists; preserved, not overwritten");
        if(!work.isDirectory()&&!work.mkdirs())throw new IOException("Cannot create separate repair directory");
        if(work.getUsableSpace()<1073741824L)throw new IOException("Repair needs 1 GiB free working space; existing build preserved");
        Map<String,String> env=new HashMap<>();env.put("LD_LIBRARY_PATH",nativeDir.getAbsolutePath());env.put("TMPDIR",work.getAbsolutePath());env.put("TW2_SHORT_TABLE_METHODS","1");
        File log=new File(work,"local-build.log"),manifest=new File(work,"repair.toml"),gen=new File(work,"generated");
        String text="[project]\nname = \"tw2_probe\"\nsdk_version = \"0.10.0\"\ngame_root = \""+LocalBuildEngine.tomlPath(input.getParentFile())+"\"\n[entrypoint]\nout_directory_path = \"generated\"\nfile_path = \""+LocalBuildEngine.tomlPath(input)+"\"\n[entrypoint.functions]\n";
        for(long hint:LocalBuildEngine.HINTS)text+=String.format(Locale.ROOT,"\"0x%08X\" = {}\n",hint);
        for(long hint:EXTRA_HINTS)text+=String.format(Locale.ROOT,"\"0x%08X\" = {}\n",hint);
        LocalBuildEngine.write(manifest,text);
        progress.update("Discovering omitted table methods locally. Existing game copy and compiled plugin preserved.");
        runner.run(Arrays.asList(new File(nativeDir,"libtw2_codegen_exec.so").getAbsolutePath(),manifest.getAbsolutePath()),env,work,log,cancel);
        LocalBuildEngine.checkCancel(cancel);
        File baselineInit=new File(local,"generated/tw2_probe_init.cpp");
        if(!baselineInit.isFile())throw new IOException("Baseline generation metadata unavailable; baseline preserved");
        String baselineText=new String(Files.readAllBytes(baselineInit.toPath()),StandardCharsets.UTF_8);
        Set<String> baselineNames=new HashSet<>();Matcher basePairs=Pattern.compile("\\{ 0x[0-9A-F]+, (sub_[0-9A-F]+) \\}").matcher(baselineText);while(basePairs.find())baselineNames.add(basePairs.group(1));
        if(baselineNames.size()<119000)throw new IOException("Baseline mapping metadata differs; refusing repair");
        String generatedRegister=new String(Files.readAllBytes(new File(gen,"tw2_probe_register.cpp").toPath()),StandardCharsets.UTF_8);
        TreeMap<String,String> added=new TreeMap<>();Matcher pairs=Pattern.compile("SetFunction\\((0x[0-9A-F]+), (sub_[0-9A-F]+)\\)").matcher(generatedRegister);
        while(pairs.find())if(!baselineNames.contains(pairs.group(2)))added.put(pairs.group(2),pairs.group(1));
        if(added.size()!=118||!added.containsKey("sub_8289AEF0")||!added.containsKey("sub_82AEF198")||!added.containsKey("sub_82472828")||!added.containsKey("sub_82F71680"))throw new IOException("Table repair discovery differs from validated set");
        TreeMap<String,String> bodies=new TreeMap<>();File[] units=gen.listFiles((d,n)->n.matches("tw2_probe_recomp\\.[0-9]+\\.cpp"));if(units==null)throw new IOException("Repair generation missing");
        Pattern bodyPattern=Pattern.compile("(?m)^DEFINE_REX_FUNC\\((sub_[0-9A-F]+)\\) \\{\n.*?^\\}",Pattern.DOTALL|Pattern.MULTILINE);
        for(File unit:units){Matcher body=bodyPattern.matcher(new String(Files.readAllBytes(unit.toPath()),StandardCharsets.UTF_8));while(body.find())if(added.containsKey(body.group(1))){if(bodies.put(body.group(1),body.group())!=null)throw new IOException("Duplicate repair body");}}
        if(bodies.size()!=added.size())throw new IOException("Missing discovered repair body");
        StringBuilder sourceText=new StringBuilder("#include \"tw2_probe_pch.h\"\n");Set<String> calls=new TreeSet<>();Pattern callPattern=Pattern.compile("\\b(sub_[0-9A-F]+)\\(ctx, base\\);");for(String body:bodies.values()){Matcher call=callPattern.matcher(body);while(call.find())calls.add(call.group(1));}
        Set<String> declarations=new TreeSet<>(bodies.keySet());declarations.addAll(calls);for(String name:declarations)sourceText.append("DECLARE_REX_FUNC(").append(name).append(");\n");for(String body:bodies.values())sourceText.append(body).append('\n');
        calls.removeAll(bodies.keySet());for(String name:calls){if(!baselineNames.contains(name))throw new IOException("Repair direct target missing from baseline");sourceText.append("extern \"C\" void ").append(name).append("(PPCContext& ctx,uint8_t* base){REX_CALL_INDIRECT_FUNC(0x").append(name.substring(4)).append(");}\n");}
        sourceText.append("extern \"C\" unsigned tw2_repair_count(){return ").append(added.size()).append(";}\n");
        sourceText.append("extern \"C\" uint32_t tw2_repair_address(unsigned i){static const uint32_t a[]={");for(String address:added.values())sourceText.append(address).append(',');sourceText.append("};return i<").append(added.size()).append("?a[i]:0;}\n");
        sourceText.append("extern \"C\" PPCFunc* tw2_repair_function(unsigned i){static PPCFunc* a[]={");for(String name:added.keySet())sourceText.append('&').append(name).append(',');sourceText.append("};return i<").append(added.size()).append("?a[i]:nullptr;}\n");
        File source=new File(work,"repair.cpp"),object=new File(work,"repair.o"),pending=new File(work,"repair.pending"),result=new File(work,"libtw2_local_repair.so");LocalBuildEngine.write(source,sourceText.toString());
        List<String> args=new ArrayList<>(Arrays.asList(new File(nativeDir,"libtw2_clang_exec.so").getAbsolutePath(),"-fintegrated-cc1","--target=aarch64-linux-android31","-std=c++23","-O0","-g0","-fPIC","-DANDROID","-DSPDLOG_FMT_EXTERNAL","--sysroot="+new File(kit,"sysroot"),"-resource-dir="+new File(kit,"clang/21")));
        for(String include:Arrays.asList("sysroot/include/c++/v1","sysroot/include/aarch64-linux-android","sdk/include","sdk/generated","sdk/fmt","sdk/spdlog","sdk/simde")){args.add("-isystem");args.add(new File(kit,include).getAbsolutePath());}
        args.addAll(Arrays.asList("-I"+gen,"-c",source.getAbsolutePath(),"-o",object.getAbsolutePath()));
        progress.update("Compiling discovered table methods, not rebuilding the existing plugin.");runner.run(args,env,work,log,cancel);
        args=new ArrayList<>(Arrays.asList(new File(nativeDir,"libtw2_lld_exec.so").getAbsolutePath(),"-flavor","gnu","-shared","--no-undefined","-soname","libtw2_local_repair.so",new File(kit,"sysroot/lib/crtbegin_so.o").getAbsolutePath(),object.getAbsolutePath(),"-L"+nativeDir,"-lrexruntime","-lc++_shared",new File(kit,"clang/21/lib/linux/libclang_rt.builtins-aarch64-android.a").getAbsolutePath(),"-L"+new File(kit,"sysroot/lib"),new File(kit,"sysroot/lib/libunwind.a").getAbsolutePath(),"-lc","-lm","-ldl","-llog",new File(kit,"sysroot/lib/crtend_so.o").getAbsolutePath(),"-o",pending.getAbsolutePath()));
        runner.run(args,env,work,log,cancel);LocalBuildEngine.checkCancel(cancel);LocalBuildEngine.verifyAarch64SharedObject(pending);
        if(!baseHash.equals(LocalBuildEngine.digest(base)))throw new IOException("Baseline changed during repair; refusing commit");
        String hash=LocalBuildEngine.digest(pending);if(!pending.setReadOnly())throw new IOException("Cannot protect repair");
        Files.move(pending.toPath(),result.toPath(),StandardCopyOption.ATOMIC_MOVE,StandardCopyOption.REPLACE_EXISTING);
        File temp=new File(work,"repair.sha256.pending");LocalBuildEngine.write(temp,hash+"\n"+LocalBuildEngine.INPUT_SHA256+"\n"+baseHash+"\n"+SET_ID+"\n");Files.move(temp.toPath(),new File(work,"repair.sha256").toPath(),StandardCopyOption.ATOMIC_MOVE,StandardCopyOption.REPLACE_EXISTING);
        if(live.exists()){File backup=new File(local,"repair-tables-v2.v4-backup");for(int i=1;backup.exists();i++)backup=new File(local,"repair-tables-v2.v4-backup."+i);Files.move(live.toPath(),backup.toPath(),StandardCopyOption.ATOMIC_MOVE);}
        Files.move(work.toPath(),live.toPath(),StandardCopyOption.ATOMIC_MOVE);
        progress.update("Local crash repair built. Existing import and plugin preserved. Start is still experimental, not verified gameplay.");
    }
}
