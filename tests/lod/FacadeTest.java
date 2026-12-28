import java.util.*;
import java.lang.reflect.*;
class FacadeTest {
 static Class<?> type(String n)throws Exception{return Class.forName("com.example.client.lod.OrionMcaChunkDecoder$"+n);}
 static Object make(String n,Object...a)throws Exception{var c=type(n).getDeclaredConstructors()[0];c.setAccessible(true);return c.newInstance(a);}
 public static void main(String[] args)throws Exception{
 var p=Array.newInstance(type("PaletteEntry"),3);
 for(int i=0;i<3;i++)Array.set(p,i,make("PaletteEntry",i==0?0:i==2?7:1,i==1?0x913244:0xabcdef));
 long[] data=new long[256];
 Arrays.fill(data,16,32,0x1111111111111111L);
 Arrays.fill(data,32,48,0x2222222222222222L);
 var sec=make("DecodedSection",-16,p,data,4,16,false,false,null);
 var chunk=make("DecodedChunk",List.of(sec),0,0);
 var m=chunk.getClass().getDeclaredMethod("facadeSample",int.class,int.class,int.class,int.class,int.class);m.setAccessible(true);
 int n=0;
 for(int w:new int[]{4,8,16})for(int x=0;x<16;x+=w)for(int z=0;z<16;z+=w)for(int f=1;f<16;f++)for(int y=-17;y<=0;y++){
 int v=(int)m.invoke(chunk,x,z,w,y,f);
 if(v!=(y==-15?0x913244:y==-14?0x1abcdef:-1))throw new Error();n++;}
 // Two rays on the west face of a 4-wide cell, one glass, one solid.
 data[32+3]=0x1111111111111111L;
 if((int)m.invoke(chunk,0,0,4,-14,1)!=0x9e7f99)throw new AssertionError("mixed facade");
 System.out.println("PASS "+n+" plus mixed facade");
 }}

