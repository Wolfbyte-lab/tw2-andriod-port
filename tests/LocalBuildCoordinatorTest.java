package com.port.witcher2.owner;
import java.io.*;import java.nio.file.*;import java.util.*;import java.util.concurrent.atomic.AtomicBoolean;
/** Fake tools test only the coordinator sequencing. Never a compiler/runtime claim. */
public final class LocalBuildCoordinatorTest {
 public static void main(String[] args)throws Exception{
  File root=Files.createTempDirectory("coordinator-test").toFile(),nativeDir=new File(root,"native"),work=new File(root,"work");nativeDir.mkdir();
  for(String name:new String[]{"libtw2_codegen_exec.so","libtw2_clang_exec.so","libtw2_lld_exec.so"}){File f=new File(nativeDir,name);Files.write(f.toPath(),new byte[]{1});f.setExecutable(true);}
  final int[] runs={0},compile={0};LocalBuildEngine engine=new LocalBuildEngine(nativeDir,new File(args[2]),work,new File(args[0]),(command,env,cwd,log,cancel)->{
   runs[0]++;if(command.get(0).endsWith("codegen_exec.so")){Files.createSymbolicLink(new File(work,"generated").toPath(),new File(args[1]).toPath());return;}
   if(command.contains("-c"))compile[0]++;
   if(command.get(0).endsWith("lld_exec.so")&&!command.contains("--no-undefined"))throw new Exception("strict link omitted");
   int index=command.indexOf("-o");if(index<0)throw new Exception("no output");File output=new File(command.get(index+1));byte[] h=new byte[64];h[0]=127;h[1]='E';h[2]='L';h[3]='F';h[4]=2;h[5]=1;h[16]=3;h[18]=(byte)183;Files.write(output.toPath(),h);
  },s->{},new AtomicBoolean());File result=engine.build();
  if(runs[0]!=335||compile[0]!=332||!result.isFile())throw new Exception("wrong command sequence "+runs[0]+" "+compile[0]);
  String marker=Files.readString(new File(work,"local-build.sha256").toPath());if(!marker.startsWith(LocalBuildEngine.digest(result)+"\n"+LocalBuildEngine.INPUT_SHA256))throw new Exception("bad marker");
  try{engine.build();throw new Exception("existing completed build overwritten");}catch(IOException expected){}
  if(runs[0]!=335)throw new Exception("tools ran on existing completed build");
  System.out.println("PASS: fake tools coordinator335 commands,332 compile steps, strict link, atomic digest marker and preservation. Not actual compilation.");
 }
}
