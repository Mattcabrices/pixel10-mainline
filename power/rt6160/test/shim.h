/* Test only: lets the test fail registration and reach the registered device. */
#include <linux/module.h>
#include <linux/regulator/driver.h>
extern bool rt6160_test_fail_register;
extern struct regulator_dev *rt6160_test_rdev;
#ifdef RT6160_SHIM_OWNER
bool rt6160_test_fail_register;
EXPORT_SYMBOL_GPL(rt6160_test_fail_register);
struct regulator_dev *rt6160_test_rdev;
EXPORT_SYMBOL_GPL(rt6160_test_rdev);
static inline struct regulator_dev *
rt6160_test_register(struct device *dev, const struct regulator_desc *desc,
		     const struct regulator_config *cfg)
{
	if (rt6160_test_fail_register)
		return ERR_PTR(-ENOMEM);
	rt6160_test_rdev = devm_regulator_register(dev, desc, cfg);
	return rt6160_test_rdev;
}
#undef devm_regulator_register
#define devm_regulator_register rt6160_test_register
#endif
