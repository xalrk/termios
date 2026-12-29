public class Hello {
    public static void main(String[] args) {
        long sum = 0;
        for (int i = 1; i <= 1_000_000; i++) sum += i % 7;
        System.out.println("hello from Java " + Runtime.version() + ", sum " + sum);
    }
}
