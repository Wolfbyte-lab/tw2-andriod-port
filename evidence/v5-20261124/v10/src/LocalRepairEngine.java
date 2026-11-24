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
    static final String SET_ID="tw2-repair-set-v10-139";
    /** v4 hint (0x82AEF198), 18 additional methods, 5 labels v4 registered, and 14 vtable/pointer-table method entries found by the v6 sweep. */
    /** Guest ranges [start,entry) whose code is split across registered entries (conditional tail calls). Addresses only. Lowered at run time from loaded guest memory by TAIL_RUNTIME. */
    static final String[][] TAIL_RANGES={{"82956D20","82956D34"},{"829A6E90","829A6F04"},{"829C3F40","829C3FAC"},{"829C4058","829C40C4"},{"82B58CE0","82B58D58"}};
    /** Generic interpreter source (no game code); unsupported patterns are rejected before any instruction runs. */
    static final String TAIL_RUNTIME="// Generic bounded interpreter for guest methods whose code is split across registered entries\n// (conditional tail calls). Reads guest instruction words from loaded guest memory at run time.\n// Contains no game code. Unsupported patterns are rejected before any instruction executes.\nstatic inline auto& tw2t_r(PPCContext& ctx,unsigned i){switch(i){case 0:return ctx.r0;case 1:return ctx.r1;case 2:return ctx.r2;case 3:return ctx.r3;case 4:return ctx.r4;case 5:return ctx.r5;case 6:return ctx.r6;case 7:return ctx.r7;case 8:return ctx.r8;case 9:return ctx.r9;case 10:return ctx.r10;case 11:return ctx.r11;case 12:return ctx.r12;case 13:return ctx.r13;case 14:return ctx.r14;case 15:return ctx.r15;case 16:return ctx.r16;case 17:return ctx.r17;case 18:return ctx.r18;case 19:return ctx.r19;case 20:return ctx.r20;case 21:return ctx.r21;case 22:return ctx.r22;case 23:return ctx.r23;case 24:return ctx.r24;case 25:return ctx.r25;case 26:return ctx.r26;case 27:return ctx.r27;case 28:return ctx.r28;case 29:return ctx.r29;case 30:return ctx.r30;case 31:return ctx.r31; default:__builtin_trap();}}\nstatic inline auto& tw2t_cr(PPCContext& ctx,unsigned i){switch(i){case 0:return ctx.cr0;case 1:return ctx.cr1;case 2:return ctx.cr2;case 3:return ctx.cr3;case 4:return ctx.cr4;case 5:return ctx.cr5;case 6:return ctx.cr6;case 7:return ctx.cr7; default:__builtin_trap();}}\nstatic inline int32_t tw2t_sx(uint32_t v){return (int32_t)(int16_t)(v&0xffff);}\nstatic inline bool tw2t_cond(PPCContext& ctx,uint32_t bo,uint32_t bi,bool& ok){auto& c=tw2t_cr(ctx,bi>>2);uint32_t b=bi&3;bool v=b==0?c.lt:b==1?c.gt:b==2?c.eq:c.so;ok=true;if(bo==12)return v;if(bo==4)return !v;ok=false;return false;}\n// Returns 0 if the range decodes entirely within the supported subset, else the offending address.\nstatic uint32_t tw2t_validate(PPCContext& ctx,uint8_t* base,uint32_t T,uint32_t E){\n if(E<=T||((E-T)&3)||(E-T)>0x200)return T;\n for(uint32_t a=T;a<E;a+=4){uint32_t x=REX_LOAD_U32(a);uint32_t op=x>>26,ra=(x>>16)&31;\n  switch(op){\n   case 32:case 36:if(ra==0)return a;break;\n   case 14:break;\n   case 15:if(ra)return a;break;\n   case 18:{if((x&3)||(x&0x3fffffc)==0)return a;uint32_t d=x&0x3fffffc;if(d&0x2000000)d|=0xFC000000u;uint32_t t=a+d;if(!(t>=T&&t<E))return a;break;}\n   case 19:if(((x>>1)&0x3ff)!=16||((x>>21)&31)!=20||(x&1)||((x>>11)&3))return a;break;\n   case 13:if(!(tw2t_sx(x)<0))return a;break;\n   case 10:case 11:if((x>>21)&3)return a;break;\n   case 31:{uint32_t xo=(x>>1)&0x3ff;if(xo==32){if(((x>>21)&3)||(x&1))return a;}else if(xo==444){if(x&1)return a;}else if(xo==467){if(((x>>11)&0x3ff)!=288)return a;}else return a;break;}\n   case 21:{uint32_t mb=(x>>6)&31,me=(x>>1)&31;if((x&1)||mb>me)return a;break;}\n   case 16:{if(x&3)return a;uint32_t bo=(x>>21)&31,bi=(x>>16)&31;uint32_t t=a+(uint32_t)tw2t_sx(x&0xfffc);bool in=t>=T&&t<E;bool ok;tw2t_cond(ctx,bo,bi,ok);if(bo==16){if(!in)return a;}else if(!ok)return a;break;}\n   default:return a;\n  }}\n return 0;}\nstatic void tw2t_run(PPCContext& ctx,uint8_t* base,uint32_t T,uint32_t E){\n uint32_t bad=tw2t_validate(ctx,base,T,E);\n if(bad){REX_FATAL(\"Tail-method lowering rejected unsupported pattern in guest range {:08X}-{:08X} at {:08X}\",T,E,bad);}\n uint32_t a=T;\n while(a<E){uint32_t x=REX_LOAD_U32(a);uint32_t op=x>>26,rd=(x>>21)&31,ra=(x>>16)&31,rb=(x>>11)&31;int32_t imm=tw2t_sx(x);\n  switch(op){\n   case 32:tw2t_r(ctx,rd).u64=REX_LOAD_U32(tw2t_r(ctx,ra).u32+imm);break;\n   case 36:REX_STORE_U32(tw2t_r(ctx,ra).u32+imm,tw2t_r(ctx,rd).u32);break;\n   case 15:tw2t_r(ctx,rd).s64=(int64_t)(int32_t)((uint32_t)(x&0xffff)<<16);break;\n   case 18:{uint32_t d=x&0x3fffffc;if(d&0x2000000)d|=0xFC000000u;a=a+d;continue;}\n   case 19:return;\n   case 14:if(ra)tw2t_r(ctx,rd).s64=tw2t_r(ctx,ra).s64+imm;else tw2t_r(ctx,rd).s64=imm;break;\n   case 13:ctx.xer.ca=tw2t_r(ctx,ra).u32>(uint32_t)(-imm-1);tw2t_r(ctx,rd).s64=tw2t_r(ctx,ra).s64+imm;tw2t_cr(ctx,0).compare<int32_t>(tw2t_r(ctx,rd).s32,0,ctx.xer);break;\n   case 10:tw2t_cr(ctx,(x>>23)&7).compare<uint32_t>(tw2t_r(ctx,ra).u32,x&0xffff,ctx.xer);break;\n   case 11:tw2t_cr(ctx,(x>>23)&7).compare<int32_t>(tw2t_r(ctx,ra).s32,imm,ctx.xer);break;\n   case 31:if(((x>>1)&0x3ff)==444)tw2t_r(ctx,ra).u64=tw2t_r(ctx,rd).u64|tw2t_r(ctx,rb).u64;else if(((x>>1)&0x3ff)==32)tw2t_cr(ctx,(x>>23)&7).compare<uint32_t>(tw2t_r(ctx,ra).u32,tw2t_r(ctx,rb).u32,ctx.xer);else ctx.ctr.u64=tw2t_r(ctx,rd).u64;break;\n   case 21:{uint32_t sh=(x>>11)&31,mb=(x>>6)&31,me=(x>>1)&31;uint64_t m=0;for(uint32_t i=mb;i<=me;i++)m|=1ULL<<(31-i);auto& s=tw2t_r(ctx,rd);tw2t_r(ctx,ra).u64=__builtin_rotateleft64(s.u32|(s.u64<<32),sh)&m;break;}\n   case 16:{uint32_t bo=rd,bi=ra;uint32_t t=a+(uint32_t)tw2t_sx(x&0xfffc);bool c;\n    if(bo==16){--ctx.ctr.u64;c=ctx.ctr.u32!=0;}else{bool ok;c=tw2t_cond(ctx,bo,bi,ok);}\n    if(c){if(t>=T&&t<E){a=t;continue;}REX_CALL_INDIRECT_FUNC(t);return;}\n    break;}\n  }\n  a+=4;}\n REX_CALL_INDIRECT_FUNC(E);}\n";
    static final long[] EXTRA_HINTS={0x828BEEF0L,0x833C0D68L,0x82AEF198L,0x82466160L,0x826C3160L,0x826C3188L,0x826C31B0L,0x82681140L,0x8289AEF0L,0x8299FCF0L,0x82AE4FB8L,0x82B56CE0L,0x82D78B70L,0x82D7EA00L,0x82D7EA50L,0x82D91730L,0x823505A8L,0x82EB6CD8L,0x82874CB4L,0x82C22534L,0x82C228F4L,
        0x82466180L,0x8299FD0CL,0x82AE4FCCL,0x82B56D2CL,0x82D9175CL,
        0x827D1570L,0x827D15F0L,0x827D1608L,0x827D1620L,0x82A771B0L,0x82DB6BE0L,0x82F2D728L,0x82F68530L,0x82636508L,0x826DF400L,0x826DF420L,0x82711770L,0x828996E0L,0x82EACC68L};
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
        if(added.size()!=134||!added.containsKey("sub_8289AEF0")||!added.containsKey("sub_82AEF198")||!added.containsKey("sub_82472828")||!added.containsKey("sub_82F71680"))throw new IOException("Table repair discovery differs from validated set");
        if(added.containsKey("sub_828BEEF0")==false||!added.containsKey("sub_833C0D68"))throw new IOException("Table repair discovery missing v8 entries");
        TreeMap<String,String> bodies=new TreeMap<>();File[] units=gen.listFiles((d,n)->n.matches("tw2_probe_recomp\\.[0-9]+\\.cpp"));if(units==null)throw new IOException("Repair generation missing");
        Pattern bodyPattern=Pattern.compile("(?m)^DEFINE_REX_FUNC\\((sub_[0-9A-F]+)\\) \\{\n.*?^\\}",Pattern.DOTALL|Pattern.MULTILINE);
        for(File unit:units){Matcher body=bodyPattern.matcher(new String(Files.readAllBytes(unit.toPath()),StandardCharsets.UTF_8));while(body.find())if(added.containsKey(body.group(1))){if(bodies.put(body.group(1),body.group())!=null)throw new IOException("Duplicate repair body");}}
        if(bodies.size()!=added.size())throw new IOException("Missing discovered repair body");
        for(String[] r:TAIL_RANGES){String n="sub_"+r[0];if(added.containsKey(n)||baselineNames.contains(n)||!baselineNames.contains("sub_"+r[1]))throw new IOException("Tail-method range inconsistent with baseline; refusing");added.put(n,"0x"+r[0]);bodies.put(n,"DEFINE_REX_FUNC("+n+") {\n\ttw2t_run(ctx, base, 0x"+r[0]+", 0x"+r[1]+");\n}");}
        if(added.size()!=139||bodies.size()!=139)throw new IOException("Repair set size differs from validated set");
        StringBuilder sourceText=new StringBuilder("#include \"tw2_probe_pch.h\"\n").append(TAIL_RUNTIME);Set<String> calls=new TreeSet<>();Pattern callPattern=Pattern.compile("\\b(sub_[0-9A-F]+)\\(ctx, base\\);");for(String body:bodies.values()){Matcher call=callPattern.matcher(body);while(call.find())calls.add(call.group(1));}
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
