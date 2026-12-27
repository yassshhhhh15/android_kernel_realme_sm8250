// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2014-2021, The Linux Foundation. All rights reserved.
 */
#include <linux/interrupt.h>
#include <linux/irqreturn.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/soc/qcom/smem_state.h>
#include <linux/suspend.h>

#define PROC_AWAKE_ID	12 /* 12th bit */
#define AWAKE_BIT	BIT(PROC_AWAKE_ID)

struct smp2p_sleepstate {
	struct qcom_smem_state *state;
	struct wakeup_source *notify_ws;
	struct notifier_block nb;
};

static int sleepstate_pm_notifier(struct notifier_block *nb,
				  unsigned long event, void *unused)
{
	struct smp2p_sleepstate *ss = container_of(nb, struct smp2p_sleepstate, nb);

	switch (event) {
	case PM_SUSPEND_PREPARE:
		qcom_smem_state_update_bits(ss->state, AWAKE_BIT, 0);
		break;
	case PM_POST_SUSPEND:
		qcom_smem_state_update_bits(ss->state, AWAKE_BIT, AWAKE_BIT);
		break;
	}

	return NOTIFY_DONE;
}

static irqreturn_t smp2p_sleepstate_handler(int irq, void *ctxt)
{
	struct smp2p_sleepstate *ss = ctxt;

	__pm_wakeup_event(ss->notify_ws, 200);
	return IRQ_HANDLED;
}

static int smp2p_sleepstate_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct smp2p_sleepstate *ss;
	unsigned int bit;
	int irq, ret;

	ss = devm_kzalloc(dev, sizeof(*ss), GFP_KERNEL);
	if (!ss)
		return -ENOMEM;

	ss->state = qcom_smem_state_get(dev, NULL, &bit);
	if (IS_ERR(ss->state))
		return PTR_ERR(ss->state);

	qcom_smem_state_update_bits(ss->state, AWAKE_BIT, AWAKE_BIT);

	ss->notify_ws = wakeup_source_register(dev, "smp2p-sleepstate");
	if (!ss->notify_ws) {
		ret = -ENOMEM;
		goto err_put_state;
	}

	irq = of_irq_get_byname(dev->of_node, "smp2p-sleepstate-in");
	if (irq <= 0) {
		ret = irq ? irq : -EPROBE_DEFER;
		goto err_ws;
	}

	ret = devm_request_threaded_irq(dev, irq, NULL,
					smp2p_sleepstate_handler,
					IRQF_ONESHOT | IRQF_TRIGGER_RISING |
					IRQF_TRIGGER_FALLING | IRQF_NO_SUSPEND,
					"smp2p_sleepstate", ss);
	if (ret) {
		dev_err(dev, "failed to request irq %d: %d\n", irq, ret);
		goto err_ws;
	}

	ss->nb.notifier_call = sleepstate_pm_notifier;
	ss->nb.priority = INT_MAX;
	ret = register_pm_notifier(&ss->nb);
	if (ret) {
		dev_err(dev, "failed to register pm notifier: %d\n", ret);
		goto err_ws;
	}

	platform_set_drvdata(pdev, ss);
	dev_info(dev, "registered SLPI sleepstate notifier (irq=%d)\n", irq);
	return 0;

err_ws:
	wakeup_source_unregister(ss->notify_ws);
err_put_state:
	qcom_smem_state_put(ss->state);
	return ret;
}

static void smp2p_sleepstate_remove(struct platform_device *pdev)
{
	struct smp2p_sleepstate *ss = platform_get_drvdata(pdev);

	unregister_pm_notifier(&ss->nb);
	wakeup_source_unregister(ss->notify_ws);
	qcom_smem_state_put(ss->state);
}

static const struct of_device_id smp2p_sleepstate_of_match[] = {
	{ .compatible = "qcom,smp2p-sleepstate" },
	{ }
};
MODULE_DEVICE_TABLE(of, smp2p_sleepstate_of_match);

static struct platform_driver smp2p_sleepstate_driver = {
	.probe = smp2p_sleepstate_probe,
	.remove = smp2p_sleepstate_remove,
	.driver = {
		.name = "smp2p_sleepstate",
		.of_match_table = smp2p_sleepstate_of_match,
	},
};
module_platform_driver(smp2p_sleepstate_driver);

MODULE_DESCRIPTION("Qualcomm SMP2P Sleep State Notifier");
MODULE_LICENSE("GPL");
