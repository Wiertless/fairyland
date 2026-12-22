# OpenJDK in interpreter mode (-Xint): javac, a jar, threads, sockets, child processes. HotSpot's interpreter is
# itself generated code: on lxk this needs JIT mode (apps.sh sets LXK_JIT), -Xint only keeps the compilers off
. "$(dirname "$0")/lib2.sh"
o='-Xint -Xmx256m -Xss1m -XX:+UseSerialGC'
cat > Main.java <<'M'
import java.net.*;
import java.util.concurrent.*;

public class Main {
    public static void main(String[] args) throws Exception {
        var pool = Executors.newFixedThreadPool(8);
        var fs = new java.util.ArrayList<Future<Integer>>();
        for (int i = 1; i <= 100; i++) { int v = i; fs.add(pool.submit(() -> v)); }
        int s = 0;
        for (var f : fs) s += f.get();
        System.out.println("threads " + s);
        try (var srv = new ServerSocket(0, 5, InetAddress.getByName("127.0.0.1"))) {
            var t = pool.submit(() -> { try (var c = srv.accept()) { c.getOutputStream().write("socket".getBytes()); } return 0; });
            try (var c = new Socket("127.0.0.1", srv.getLocalPort())) { System.out.println(new String(c.getInputStream().readAllBytes())); }
            t.get();
        }
        pool.shutdown();
        var p = new ProcessBuilder("sh", "-c", "echo child; exit 7").start();
        System.out.println(new String(p.getInputStream().readAllBytes()).trim() + " " + p.waitFor());
        try { Object o = null; o.hashCode(); } catch (NullPointerException e) { System.out.println("npe"); }
    }
}
M
is version ok sh -c "java $o -version >v.log 2>&1 && grep -q 'interpreted mode' v.log && echo ok || head -40 v.log"
[ $fails = 0 ] || finish
chk javac timeout 500 javac -J-Xint Main.java
want='threads 5050
socket
child 7
npe'
is run "$want" timeout 200 java $o -cp . Main
chk jar timeout 300 jar -J-Xint --create --file m.jar --main-class Main Main.class
is run-jar "$want" timeout 200 java $o -jar m.jar
finish
