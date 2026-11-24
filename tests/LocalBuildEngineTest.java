package com.port.witcher2.owner;
import java.io.*;import java.nio.file.*;import java.util.*;import java.util.concurrent.atomic.AtomicBoolean;
public final class LocalBuildEngineTest {
  static void check(boolean condition,String message){if(!condition)throw new AssertionError(message);}
  public static void main(String[] args)throws Exception{
    File root=Files.createTempDirectory("local-build-tests").toFile();
    File input=new File(root,"test.xex");Files.write(input.toPath(),new byte[]{1,2,3});AtomicBoolean cancel=new AtomicBoolean();final int[] runs={0};
    LocalBuildEngine e=new LocalBuildEngine(root,root,new File(root,"work"),input,(a,b,c,d,f)->{runs[0]++;},s->{},cancel);
    try{e.build();throw new AssertionError("Bad XEX accepted");}catch(IOException expected){check(expected.getMessage().contains("mismatch"),"wrong rejection");}check(runs[0]==0,"command ran before exact input verification");
    cancel.set(true);try{LocalBuildEngine.checkCancel(cancel);throw new AssertionError("cancel ignored");}catch(InterruptedIOException expected){}
    File elf=new File(root,"out.so");byte[] h=new byte[64];h[0]=127;h[1]='E';h[2]='L';h[3]='F';h[4]=2;h[5]=1;h[16]=3;h[18]=(byte)183;Files.write(elf.toPath(),h);LocalBuildEngine.verifyAarch64SharedObject(elf);h[18]=62;Files.write(elf.toPath(),h);try{LocalBuildEngine.verifyAarch64SharedObject(elf);throw new AssertionError("wrong ABI accepted");}catch(IOException expected){}
    check(LocalBuildEngine.tomlPath(new File(root,"a\"b\\c")).contains("a\\\"b\\\\c"),"TOML escaping");
    File gen=new File(args[0]),objects=new File(root,"objects");objects.mkdir();List<File> sources=LocalBuildEngine.partitionRegistration(gen,objects);check(sources.size()==331,"331 sources expected");long pairs=0;for(File source:sources)if(source.getName().startsWith("tw2_local_register_")){String text=Files.readString(source.toPath());pairs+=text.split("registrar->SetFunction",-1).length-1;}check(pairs==119739,"registration lost");
    System.out.println("PASS: wrong input has zero effects, cancellation, ELF/ABI rejection, path escaping, exact 119739 mappings split into 331 sources");
  }
}
