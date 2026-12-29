#include "../../main/llm/diagnostic.h"
#include <assert.h>
#include <stdio.h>
int main(void) {
    assert(model_classify(ESP_OK, 200) == MODEL_OK);
    assert(model_classify(ESP_ERR_NO_MEM, 0) == MODEL_MEMORY);
    assert(model_classify(ESP_ERR_INVALID_STATE, 0) == MODEL_KEY);
    assert(model_classify(ESP_FAIL, 200) == MODEL_JSON);
    assert(model_classify(ESP_FAIL, 401) == MODEL_AUTH);
    assert(model_classify(ESP_FAIL, 403) == MODEL_DENIED);
    assert(model_classify(ESP_FAIL, 429) == MODEL_RATE);
    for (int i = 400; i < 600; ++i)
        assert(model_can_retry(model_classify(ESP_FAIL, i)) == (i == 408 || i >= 500));
    assert(model_can_retry(model_classify(ESP_FAIL, 0)));
    puts("Model retry policy: PASS");
}
