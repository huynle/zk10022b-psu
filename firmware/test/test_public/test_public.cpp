// Publication lint: the repository must not carry private hosts, local paths, internal identifiers or private keys.
// Runs ../scripts/check_public.sh (cwd of the native tests is firmware/). The canaries below are split into adjacent string
// literals so that this file itself never matches the patterns it tests.
#include <unity.h>

#include <cstdio>
#include <cstdlib>
#include <string>
#include <sys/wait.h>
#include <unistd.h>

static int sh(const std::string& cmd) {
    int r = std::system(cmd.c_str());
    return WIFEXITED(r) ? WEXITSTATUS(r) : -1;
}

static std::string tempDir() {
    char tmpl[] = "/tmp/check_public_XXXXXX";
    const char* d = mkdtemp(tmpl);
    TEST_ASSERT_NOT_NULL(d);
    return d;
}

static void writeFile(const std::string& path, const std::string& body) {
    FILE* f = std::fopen(path.c_str(), "w");
    TEST_ASSERT_NOT_NULL(f);
    std::fputs(body.c_str(), f);
    std::fclose(f);
}

static int checkDir(const std::string& dir) { return sh("sh ../scripts/check_public.sh '" + dir + "' > /dev/null 2>&1"); }

void test_the_repository_passes_the_publication_check() {
    TEST_ASSERT_EQUAL_MESSAGE(0, sh("sh ../scripts/check_public.sh .. 1>&2"), "scripts/check_public.sh found private content (see stderr)");
}

void test_a_clean_tree_passes() {
    std::string d = tempDir();
    writeFile(d + "/ok.md", "gateway 192.0.2.10, broker mqtt.example.org, softAP 192.168.4.1\nrefuses_the_write\n");
    TEST_ASSERT_EQUAL(0, checkDir(d));
    sh("rm -rf '" + d + "'");
}

void test_every_canary_is_caught() {
    const char* canaries[] = {
        "host 10." "1.10.30",
        "path /Us" "ers/someone/x",
        "session se" "s_e35ad2296ffe",
        "ssh bar" "uch",
        "see Br" "ain decision",
        "repo huynle/in" "fra",
        "per AD" "R 0050",
        "mac e8:3" "d:c1:00:11:22",
        "MAC E8:3" "D:C1:00:11:22",
        "wifi Aero" "Net",
        "-----BEGIN EC PRIV" "ATE KEY-----",
        "-----BEGIN PRIV" "ATE KEY-----",
    };
    for (const char* c : canaries) {
        std::string d = tempDir();
        writeFile(d + "/leak.txt", std::string("line one\n") + c + "\n");
        TEST_ASSERT_EQUAL_MESSAGE(1, checkDir(d), c);
        sh("rm -rf '" + d + "'");
    }
}

void test_a_missing_directory_is_an_error_not_a_pass() {
    TEST_ASSERT_NOT_EQUAL(0, checkDir("/nonexistent/check_public_dir"));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_the_repository_passes_the_publication_check);
    RUN_TEST(test_a_clean_tree_passes);
    RUN_TEST(test_every_canary_is_caught);
    RUN_TEST(test_a_missing_directory_is_an_error_not_a_pass);
    return UNITY_END();
}
