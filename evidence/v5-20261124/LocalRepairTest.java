package com.port.witcher2.owner;
import org.junit.*;import static org.junit.Assert.*;import java.io.*;import java.nio.file.*;import java.util.concurrent.atomic.AtomicBoolean;
public class LocalRepairTest {
 @Test public void extractsOnlyOneGeneratedBody()throws Exception {String s="ignored\nDEFINE_REX_FUNC(sub_82F71680) {\n  genuine();\n}\nDEFINE_REX_FUNC(other) {\n other();\n}\n";String output=LocalRepairEngine.extract(s);assertTrue(output.contains("genuine();"));assertFalse(output.contains("other();"));try{LocalRepairEngine.extract(s+s);fail();}catch(IOException expected){}try{LocalRepairEngine.extract("none");fail();}catch(IOException expected){}}
 @Test public void cancelledRepairDoesNotTouchBaseline()throws Exception {File root=Files.createTempDirectory("repair-cancel").toFile();File baseline=new File(root,"libtw2_local_game.so");Files.write(baseline.toPath(),new byte[]{7,8,9});try{LocalRepairEngine.build(root,root,root,new File(root,"input"),(a,e,c,l,k)->{throw new AssertionError("no subprocess");},s->{},new AtomicBoolean(true));fail();}catch(InterruptedIOException expected){}assertArrayEquals(new byte[]{7,8,9},Files.readAllBytes(baseline.toPath()));}
 @Test public void readinessNeedsSeparateCommittedMarker()throws Exception{File local=Files.createTempDirectory("repair-ready").toFile(),repair=new File(local,"repair-tables-v2");repair.mkdir();assertFalse(LocalRepairEngine.ready(local));new File(repair,"libtw2_local_repair.so").createNewFile();assertFalse(LocalRepairEngine.ready(local));new File(repair,"repair.sha256").createNewFile();assertFalse("old-format marker is not v5",LocalRepairEngine.ready(local));Files.write(new File(repair,"repair.sha256").toPath(),("h\ninput\nbase\n"+LocalRepairEngine.SET_ID+"\n").getBytes("UTF-8"));assertTrue(LocalRepairEngine.ready(local));}
 @Test public void configCaseLookupIsReadOnly()throws Exception{File root=Files.createTempDirectory("config-candidates").toFile(),folder=new File(root,"Data/Config/Base");folder.mkdirs();File file=new File(folder,"User.ini");Files.write(file.toPath(),new byte[]{1,2});String text=LocalConfigReport.read(root);assertTrue(text.contains("data/config/base/User.ini: file, 2 bytes"));assertTrue(text.contains("data/config/base/Rendering.ini: not found"));assertArrayEquals(new byte[]{1,2},Files.readAllBytes(file.toPath()));}
 @Test public void stagedRepairCommandsAndCommitPreserveBaseline()throws Exception {
  File root=Files.createTempDirectory("repair-pipeline").toFile(),local=new File(root,"local"),kit=new File(root,"kit"),nativeDir=new File(root,"native");local.mkdir();kit.mkdir();nativeDir.mkdir();
  File input=new File("/downloads/tw2-default.xex");assertTrue(input.isFile());
  File baseline=new File(local,"libtw2_local_game.so");Files.write(baseline.toPath(),new byte[]{1,3,5,7});String hash=LocalBuildEngine.digest(baseline);Files.write(new File(local,"local-build.sha256").toPath(),(hash+"\n"+LocalBuildEngine.INPUT_SHA256+"\n").getBytes("UTF-8"));
  File meta=new File(local,"generated");meta.mkdir();StringBuilder mappings=new StringBuilder();for(int i=0;i<119001;i++)mappings.append("{ 0x82340000, sub_").append(Integer.toHexString(0x82340000+i*4).toUpperCase()).append(" },\n");Files.write(new File(meta,"tw2_probe_init.cpp").toPath(),mappings.toString().getBytes("UTF-8"));
  File oldRepair=new File(local,"repair-tables-v2");oldRepair.mkdir();Files.write(new File(oldRepair,"libtw2_local_repair.so").toPath(),new byte[]{9,9});Files.write(new File(oldRepair,"repair.sha256").toPath(),"oldhash\n".getBytes("UTF-8"));
  java.util.List<java.util.List<String>> commands=new java.util.ArrayList<>();
  LocalBuildEngine.Runner runner=(args,env,cwd,log,cancel)->{
   commands.add(new java.util.ArrayList<>(args));assertTrue(cwd.getCanonicalPath().startsWith(local.getCanonicalPath()+File.separator));assertFalse(args.contains(baseline.getAbsolutePath()));
   if(commands.size()==1){File gen=new File(cwd,"generated");gen.mkdir();StringBuilder bodies=new StringBuilder(),registrations=new StringBuilder();for(int i=0;i<118;i++){String name=i==0?"sub_82F71680":i==1?"sub_82472828":i==2?"sub_82AEF198":i==3?"sub_8289AEF0":String.format("sub_%08X",0x83000000+i*4);bodies.append("DEFINE_REX_FUNC(").append(name).append(") {\n  real_body();\n}\n");registrations.append("registrar->SetFunction(0x").append(name.substring(4)).append(", ").append(name).append(");\n");}Files.write(new File(gen,"tw2_probe_recomp.213.cpp").toPath(),bodies.toString().getBytes("UTF-8"));Files.write(new File(gen,"tw2_probe_register.cpp").toPath(),registrations.toString().getBytes("UTF-8"));assertEquals("1",env.get("TW2_SHORT_TABLE_METHODS"));}
   if(commands.size()==2)assertTrue(args.contains("-c"));
   if(commands.size()==3){assertTrue(args.contains("--no-undefined"));File out=new File(args.get(args.indexOf("-o")+1));byte[] elf=new byte[64];elf[0]=127;elf[1]='E';elf[2]='L';elf[3]='F';elf[4]=2;elf[5]=1;elf[16]=3;elf[18]=(byte)183;Files.write(out.toPath(),elf);}
  };
  LocalRepairEngine.build(nativeDir,kit,local,input,runner,x->{},new AtomicBoolean(false));assertEquals(3,commands.size());assertTrue(LocalRepairEngine.ready(local));assertEquals(hash,LocalBuildEngine.digest(baseline));java.util.List<String> lines=Files.readAllLines(new File(local,"repair-tables-v2/repair.sha256").toPath());assertEquals(hash,lines.get(2));assertEquals(LocalRepairEngine.SET_ID,lines.get(3));File backup=new File(local,"repair-tables-v2.v4-backup");assertArrayEquals(new byte[]{9,9},Files.readAllBytes(new File(backup,"libtw2_local_repair.so").toPath()));assertFalse(new File(local,"repair-tables-v5-build").exists());assertTrue(new String(Files.readAllBytes(new File(local,"repair-tables-v2/repair.toml").toPath()),"UTF-8").contains("\"0x8289AEF0\""));
 }

 @Test public void interruptedSwapIsRecovered()throws Exception{
  for(boolean completeBuild:new boolean[]{true,false}){
   File root=Files.createTempDirectory("repair-recover").toFile();
   File backup=new File(root,"repair-tables-v2.v4-backup");backup.mkdir();Files.write(new File(backup,"libtw2_local_repair.so").toPath(),new byte[]{9});Files.write(new File(backup,"repair.sha256").toPath(),"old\n".getBytes("UTF-8"));
   File work=new File(root,"repair-tables-v5-build");work.mkdir();Files.write(new File(work,"libtw2_local_repair.so").toPath(),new byte[]{5});
   if(completeBuild)Files.write(new File(work,"repair.sha256").toPath(),("h\ni\nb\n"+LocalRepairEngine.SET_ID+"\n").getBytes("UTF-8"));
   LocalRepairEngine.recover(root);
   File live=new File(root,"repair-tables-v2");assertTrue(live.isDirectory());
   assertArrayEquals(completeBuild?new byte[]{5}:new byte[]{9},Files.readAllBytes(new File(live,"libtw2_local_repair.so").toPath()));
   assertEquals(completeBuild,LocalRepairEngine.ready(root));
  }
 }
}
