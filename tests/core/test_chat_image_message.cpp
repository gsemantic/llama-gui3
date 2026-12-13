#include "../../include/ui/chat_image_message.h"
#include "../test_framework.h"

using namespace llama_gui::ui::chat_image_message;

void test_roundtrip() {
    const std::string content = encode("/tmp/image.png", "рыжий кот");
    std::string path;
    std::string caption;
    TEST_ASSERT_TRUE(decode(content, path, caption));
    TEST_ASSERT_EQUAL(path, std::string("/tmp/image.png"));
    TEST_ASSERT_EQUAL(caption, std::string("рыжий кот"));
}

void test_empty_caption_roundtrip() {
    std::string path;
    std::string caption;
    TEST_ASSERT_TRUE(decode(encode("/tmp/a.png", ""), path, caption));
    TEST_ASSERT_EQUAL(path, std::string("/tmp/a.png"));
    TEST_ASSERT_TRUE(caption.empty());
}

void test_rejects_garbage() {
    std::string path = "unchanged";
    std::string caption = "unchanged";
    TEST_ASSERT_FALSE(decode("not json", path, caption));
    TEST_ASSERT_FALSE(decode(R"({"caption":"no path"})", path, caption));
    TEST_ASSERT_FALSE(decode(R"({"path":""})", path, caption));
    TEST_ASSERT_FALSE(decode(R"({"path":42})", path, caption));
    TEST_ASSERT_EQUAL(path, std::string("unchanged"));
    TEST_ASSERT_EQUAL(caption, std::string("unchanged"));
}

int main() {
    REGISTER_TEST(test_roundtrip);
    REGISTER_TEST(test_empty_caption_roundtrip);
    REGISTER_TEST(test_rejects_garbage);
    return test::TestRunner::instance().run();
}
