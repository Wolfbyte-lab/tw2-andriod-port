package com.port.witcher2.owner;
import java.io.*;import java.util.concurrent.atomic.AtomicInteger;
public final class ImportChecksTest {
 interface Checked {void run() throws Exception;}
 static void rejected(Checked call) throws Exception {try{call.run();}catch(IllegalStateException expected){return;}throw new AssertionError("not rejected");}
 public static void main(String[] args) throws Exception {
  String hash=ImportChecks.hash(new ByteArrayInputStream(new byte[]{97,98,99}),()->false);
  if(!hash.equals("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"))throw new AssertionError("SHA256 fixture");
  for(String bad:new String[]{null,"",".","..","../x","x/y","x\\y","x\0y",".import-complete"})rejected(()->ImportChecks.checkName(bad));
  ImportChecks.checkName("base_scripts.dzip");ImportChecks.checkName("default.xex");
  rejected(()->ImportChecks.hash(null,()->false));
  AtomicInteger reads=new AtomicInteger();
  InputStream input=new InputStream(){public int read(){reads.incrementAndGet();return 1;}};
  rejected(()->ImportChecks.hash(input,()->true));if(reads.get()!=0)throw new AssertionError("read despite cancellation");
  Thread.currentThread().interrupt();rejected(()->ImportChecks.checkCancelled(()->false));Thread.interrupted();
  InputStream failed=new InputStream(){public int read()throws IOException{throw new IOException("synthetic source read failure");}};
  try{ImportChecks.hash(failed,()->false);throw new AssertionError("IO failure hidden");}catch(IOException expected){}
  System.out.println("PASS hash fixture, unsafe names, cancellation before read, interrupted thread, IO failure propagation. Android SAF unverified.");
 }
}
