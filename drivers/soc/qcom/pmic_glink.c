// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2019-2020, The Linux Foundation. All rights reserved.
 * Copyright (c) 2022, Linaro Ltd
 */
#include <linux/auxiliary_bus.h>
#include <linux/cleanup.h>
#include <linux/delay.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/rpmsg.h>
#include <linux/slab.h>
#include <linux/soc/qcom/pdr.h>
#include <linux/soc/qcom/pmic_glink.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/suspend.h>
#include <linux/workqueue.h>

#define PMIC_GLINK_SEND_TIMEOUT (5 * HZ)
#define PMIC_GLINK_MAX_NOTIFICATIONS 64

enum {
	PMIC_GLINK_CLIENT_BATT = 0,
	PMIC_GLINK_CLIENT_ALTMODE,
	PMIC_GLINK_CLIENT_UCSI,
	PMIC_GLINK_CLIENT_RTC,
};

struct pmic_glink_data {
	unsigned long	client_mask;
	const char	*charger_pdr_service_name;
	const char	*charger_pdr_service_path;
};

struct pmic_glink {
	struct device *dev;
	struct pdr_handle *pdr;

	struct rpmsg_endpoint *ept;

	const struct pmic_glink_data *data;

	struct auxiliary_device altmode_aux;
	struct auxiliary_device ps_aux;
	struct auxiliary_device ucsi_aux;
	struct auxiliary_device rtc_aux;

	/* serializing client_state, service_state and pdr_state updates */
	struct mutex state_lock;
	unsigned int client_state;	/* last state passed on to the clients */
	unsigned int service_state;	/* last state queued for the clients */
	unsigned int pdr_state;
	bool pdr_available;

	/* serializing clients list updates */
	spinlock_t client_lock;
	struct list_head clients;

	/* serializing the queue of events for the clients */
	spinlock_t event_lock;
	struct list_head events;
	unsigned int num_notifications;
	unsigned int num_dropped;
	struct work_struct deliver_work;

	struct wakeup_source *ws;
};

static struct pmic_glink *__pmic_glink;
static DEFINE_MUTEX(__pmic_glink_lock);

struct pmic_glink_client {
	struct list_head node;

	struct pmic_glink *pg;
	struct device *dev;
	unsigned int id;

	void (*cb)(const void *data, size_t len, void *priv);
	void (*pdr_notify)(void *priv, int state);
	bool (*wakeup_filter)(const void *data, size_t len, void *priv);
	void *priv;
};

/* A notification, or a change of the service state if @len is 0 */
struct pmic_glink_event {
	struct list_head node;
	unsigned int state;
	size_t len;
	u8 data[] __counted_by(len);
};

static void _devm_pmic_glink_release_client(struct device *dev, void *res)
{
	struct pmic_glink_client *client = (struct pmic_glink_client *)res;
	struct pmic_glink *pg = client->pg;
	unsigned long flags;

	spin_lock_irqsave(&pg->client_lock, flags);
	list_del(&client->node);
	spin_unlock_irqrestore(&pg->client_lock, flags);
}

/**
 * devm_pmic_glink_client_alloc() - allocate a client of the PMIC GLINK service
 * @dev:	client device, a child of the pmic_glink device
 * @id:		owner of the messages for the client
 * @cb:		called, in atomic context, with the messages for the client
 * @pdr:	called, in atomic context, with the state of the remote service
 * @priv:	passed to @cb, @pdr and the wakeup filter
 *
 * A notification for a client whose @dev may wake up the system, see
 * device_may_wakeup(), is a wakeup event, unless the wakeup filter of the
 * client rejects it. Notifications that arrive during system sleep reach @cb
 * once the system has resumed, only the latest one of identical notifications.
 *
 * Return: the client, to be registered with pmic_glink_client_register(), or
 * an ERR_PTR() on failure.
 */
struct pmic_glink_client *devm_pmic_glink_client_alloc(struct device *dev,
						       unsigned int id,
						       void (*cb)(const void *, size_t, void *),
						       void (*pdr)(void *, int),
						       void *priv)
{
	struct pmic_glink_client *client;
	struct pmic_glink *pg = dev_get_drvdata(dev->parent);

	client = devres_alloc(_devm_pmic_glink_release_client, sizeof(*client), GFP_KERNEL);
	if (!client)
		return ERR_PTR(-ENOMEM);

	client->pg = pg;
	client->dev = dev;
	client->id = id;
	client->cb = cb;
	client->pdr_notify = pdr;
	client->priv = priv;
	INIT_LIST_HEAD(&client->node);

	devres_add(dev, client);

	return client;
}
EXPORT_SYMBOL_GPL(devm_pmic_glink_client_alloc);

/**
 * pmic_glink_client_set_wakeup_filter() - select the wakeup notifications
 * @client:	client from devm_pmic_glink_client_alloc(), not registered yet
 * @filter:	called, in atomic context, with each notification for the client
 *		while its device may wake up the system; returns true to wake
 *		the system up
 *
 * Without a filter, every notification for the client is a wakeup event.
 */
void pmic_glink_client_set_wakeup_filter(struct pmic_glink_client *client,
					 bool (*filter)(const void *, size_t, void *))
{
	client->wakeup_filter = filter;
}
EXPORT_SYMBOL_GPL(pmic_glink_client_set_wakeup_filter);

void pmic_glink_client_register(struct pmic_glink_client *client)
{
	struct pmic_glink *pg = client->pg;
	unsigned long flags;

	guard(mutex)(&pg->state_lock);
	spin_lock_irqsave(&pg->client_lock, flags);

	list_add(&client->node, &pg->clients);
	client->pdr_notify(client->priv, pg->client_state);

	spin_unlock_irqrestore(&pg->client_lock, flags);
}
EXPORT_SYMBOL_GPL(pmic_glink_client_register);

int pmic_glink_send(struct pmic_glink_client *client, void *data, size_t len)
{
	struct pmic_glink *pg = client->pg;
	bool timeout_reached = false;
	unsigned long start;
	int ret;

	guard(mutex)(&pg->state_lock);
	if (!pg->ept) {
		return -ECONNRESET;
	}

	start = jiffies;
	for (;;) {
		ret = rpmsg_send(pg->ept, data, len);
		if (ret != -EAGAIN)
			break;

		if (timeout_reached) {
			ret = -ETIMEDOUT;
			break;
		}

		usleep_range(1000, 5000);
		timeout_reached = time_after(jiffies, start + PMIC_GLINK_SEND_TIMEOUT);
	}

	return ret;
}
EXPORT_SYMBOL_GPL(pmic_glink_send);

static bool pmic_glink_is_wakeup_event(struct pmic_glink *pg, const void *data, size_t len)
{
	const struct pmic_glink_hdr *hdr = data;
	struct pmic_glink_client *client;

	guard(spinlock_irqsave)(&pg->client_lock);

	list_for_each_entry(client, &pg->clients, node) {
		if (client->id != le32_to_cpu(hdr->owner) || !device_may_wakeup(client->dev))
			continue;

		if (!client->wakeup_filter || client->wakeup_filter(data, len, client->priv))
			return true;
	}

	return false;
}

static void pmic_glink_dispatch(struct pmic_glink *pg, const void *data, size_t len)
{
	const struct pmic_glink_hdr *hdr = data;
	struct pmic_glink_client *client;
	unsigned long flags;

	spin_lock_irqsave(&pg->client_lock, flags);
	list_for_each_entry(client, &pg->clients, node) {
		if (client->id == le32_to_cpu(hdr->owner))
			client->cb(data, len, client->priv);
	}
	spin_unlock_irqrestore(&pg->client_lock, flags);
}

static void pmic_glink_add_notification(struct pmic_glink *pg, const void *data, size_t len)
{
	struct pmic_glink_event *event;

	lockdep_assert_held(&pg->event_lock);

	/* An identical notification brings nothing new, keep the latest one */
	list_for_each_entry(event, &pg->events, node) {
		if (event->len == len && !memcmp(event->data, data, len)) {
			list_move_tail(&event->node, &pg->events);
			return;
		}
	}

	if (pg->num_notifications == PMIC_GLINK_MAX_NOTIFICATIONS) {
		list_for_each_entry(event, &pg->events, node) {
			if (event->len)
				break;
		}
		list_del(&event->node);
		kfree(event);
		pg->num_notifications--;
		pg->num_dropped++;
	}

	event = kmalloc_flex(*event, data, len, GFP_ATOMIC);
	if (!event) {
		pg->num_dropped++;
		return;
	}

	event->len = len;
	memcpy(event->data, data, len);
	list_add_tail(&event->node, &pg->events);
	pg->num_notifications++;
}

static int pmic_glink_rpmsg_callback(struct rpmsg_device *rpdev, void *data,
				     int len, void *priv, u32 addr)
{
	struct pmic_glink_hdr *hdr;
	struct pmic_glink *pg = dev_get_drvdata(&rpdev->dev);
	bool wakeup;

	if (len < sizeof(*hdr)) {
		dev_warn(pg->dev, "ignoring truncated message\n");
		return 0;
	}

	hdr = data;

	/* The sender of a request is waiting for the response */
	if (le32_to_cpu(hdr->type) == PMIC_GLINK_REQ_RESP) {
		pmic_glink_dispatch(pg, data, len);
		return 0;
	}

	wakeup = pmic_glink_is_wakeup_event(pg, data, len);

	guard(spinlock_irqsave)(&pg->event_lock);

	/* Keep the system awake until the notification has been passed on */
	if (wakeup) {
		__pm_stay_awake(pg->ws);
		pm_system_wakeup();
	}

	pmic_glink_add_notification(pg, data, len);
	queue_work(system_freezable_wq, &pg->deliver_work);

	return 0;
}

static void pmic_glink_aux_release(struct device *dev)
{
	of_node_put(dev->of_node);
}

static int pmic_glink_add_aux_device(struct pmic_glink *pg,
				     struct auxiliary_device *aux,
				     const char *name)
{
	struct device *parent = pg->dev;
	int ret;

	aux->name = name;
	aux->dev.parent = parent;
	aux->dev.release = pmic_glink_aux_release;
	device_set_of_node_from_dev(&aux->dev, parent);
	ret = auxiliary_device_init(aux);
	if (ret) {
		of_node_put(aux->dev.of_node);
		return ret;
	}

	ret = auxiliary_device_add(aux);
	if (ret)
		auxiliary_device_uninit(aux);

	return ret;
}

static void pmic_glink_del_aux_device(struct pmic_glink *pg,
				      struct auxiliary_device *aux)
{
	auxiliary_device_delete(aux);
	auxiliary_device_uninit(aux);
}

static void pmic_glink_update_state(struct pmic_glink *pg)
{
	unsigned int new_state = pg->service_state;
	struct pmic_glink_event *event;

	lockdep_assert_held(&pg->state_lock);

	if (pg->service_state != SERVREG_SERVICE_STATE_UP) {
		if (pg->pdr_state == SERVREG_SERVICE_STATE_UP && pg->ept)
			new_state = SERVREG_SERVICE_STATE_UP;
	} else {
		if (pg->pdr_state == SERVREG_SERVICE_STATE_DOWN || !pg->ept)
			new_state = SERVREG_SERVICE_STATE_DOWN;
	}

	if (new_state == pg->service_state)
		return;

	event = kzalloc_obj(*event);
	if (!event)
		return;

	event->state = new_state;
	pg->service_state = new_state;

	guard(spinlock_irqsave)(&pg->event_lock);

	list_add_tail(&event->node, &pg->events);
	queue_work(system_freezable_wq, &pg->deliver_work);
}

static void pmic_glink_notify_state(struct pmic_glink *pg, unsigned int state)
{
	struct pmic_glink_client *client;
	unsigned long flags;

	guard(mutex)(&pg->state_lock);

	spin_lock_irqsave(&pg->client_lock, flags);
	list_for_each_entry(client, &pg->clients, node)
		client->pdr_notify(client->priv, state);
	spin_unlock_irqrestore(&pg->client_lock, flags);
	pg->client_state = state;
}

static void pmic_glink_deliver_work(struct work_struct *work)
{
	struct pmic_glink *pg = container_of(work, struct pmic_glink, deliver_work);
	struct pmic_glink_event *event;
	unsigned int dropped;
	unsigned long flags;

	for (;;) {
		spin_lock_irqsave(&pg->event_lock, flags);
		event = list_first_entry_or_null(&pg->events, struct pmic_glink_event, node);
		if (!event) {
			dropped = pg->num_dropped;
			pg->num_dropped = 0;
			__pm_relax(pg->ws);
			spin_unlock_irqrestore(&pg->event_lock, flags);
			break;
		}

		list_del(&event->node);
		if (event->len)
			pg->num_notifications--;
		spin_unlock_irqrestore(&pg->event_lock, flags);

		if (event->len)
			pmic_glink_dispatch(pg, event->data, event->len);
		else
			pmic_glink_notify_state(pg, event->state);
		kfree(event);
	}

	if (dropped)
		dev_warn(pg->dev, "%u notifications lost\n", dropped);
}

static void pmic_glink_release_events(void *data)
{
	struct pmic_glink *pg = data;
	struct pmic_glink_event *event, *tmp;

	disable_work_sync(&pg->deliver_work);

	list_for_each_entry_safe(event, tmp, &pg->events, node)
		kfree(event);
}

static void pmic_glink_pdr_callback(int state, char *svc_path, void *priv)
{
	struct pmic_glink *pg = priv;

	guard(mutex)(&pg->state_lock);
	pg->pdr_state = state;

	pmic_glink_update_state(pg);
}

static int pmic_glink_rpmsg_probe(struct rpmsg_device *rpdev)
{
	struct pmic_glink *pg;

	guard(mutex)(&__pmic_glink_lock);
	pg = __pmic_glink;
	if (!pg)
		return dev_err_probe(&rpdev->dev, -ENODEV, "no pmic_glink device to attach to\n");

	dev_set_drvdata(&rpdev->dev, pg);
	pg->pdr_available = rpdev->id.driver_data;

	guard(mutex)(&pg->state_lock);
	pg->ept = rpdev->ept;
	if (!pg->pdr_available)
		pg->pdr_state = SERVREG_SERVICE_STATE_UP;
	pmic_glink_update_state(pg);

	return 0;
}

static void pmic_glink_rpmsg_remove(struct rpmsg_device *rpdev)
{
	struct pmic_glink *pg;

	guard(mutex)(&__pmic_glink_lock);
	pg = __pmic_glink;
	if (!pg)
		return;

	guard(mutex)(&pg->state_lock);
	pg->ept = NULL;
	if (!pg->pdr_available)
		pg->pdr_state = SERVREG_SERVICE_STATE_DOWN;
	pmic_glink_update_state(pg);
}

static const struct rpmsg_device_id pmic_glink_rpmsg_id_match[] = {
	{.name = "PMIC_RTR_ADSP_APPS", .driver_data = true },
	{.name = "PMIC_RTR_SOCCP_APPS", .driver_data = false },
	{}
};

static struct rpmsg_driver pmic_glink_rpmsg_driver = {
	.probe = pmic_glink_rpmsg_probe,
	.remove = pmic_glink_rpmsg_remove,
	.callback = pmic_glink_rpmsg_callback,
	.id_table = pmic_glink_rpmsg_id_match,
	.drv  = {
		.name  = "qcom_pmic_glink_rpmsg",
	},
};

static void pmic_glink_unregister_wakeup_source(void *ws)
{
	wakeup_source_unregister(ws);
}

static int pmic_glink_probe(struct platform_device *pdev)
{
	struct pdr_service *service;
	struct pmic_glink *pg;
	int ret;

	pg = devm_kzalloc(&pdev->dev, sizeof(*pg), GFP_KERNEL);
	if (!pg)
		return -ENOMEM;

	dev_set_drvdata(&pdev->dev, pg);

	pg->dev = &pdev->dev;

	INIT_LIST_HEAD(&pg->clients);
	spin_lock_init(&pg->client_lock);
	mutex_init(&pg->state_lock);

	pg->ws = wakeup_source_register(&pdev->dev, dev_name(&pdev->dev));
	if (!pg->ws && IS_ENABLED(CONFIG_PM_SLEEP))
		return -ENOMEM;

	ret = devm_add_action_or_reset(&pdev->dev, pmic_glink_unregister_wakeup_source, pg->ws);
	if (ret)
		return ret;

	INIT_LIST_HEAD(&pg->events);
	spin_lock_init(&pg->event_lock);
	INIT_WORK(&pg->deliver_work, pmic_glink_deliver_work);

	ret = devm_add_action_or_reset(&pdev->dev, pmic_glink_release_events, pg);
	if (ret)
		return ret;

	pg->data = of_device_get_match_data(&pdev->dev);
	if (!pg->data)
		return -EINVAL;

	pg->pdr = pdr_handle_alloc(pmic_glink_pdr_callback, pg);
	if (IS_ERR(pg->pdr)) {
		ret = dev_err_probe(&pdev->dev, PTR_ERR(pg->pdr),
				    "failed to initialize pdr\n");
		return ret;
	}

	if (pg->data->client_mask & BIT(PMIC_GLINK_CLIENT_UCSI)) {
		ret = pmic_glink_add_aux_device(pg, &pg->ucsi_aux, "ucsi");
		if (ret)
			goto out_release_pdr_handle;
	}
	if (pg->data->client_mask & BIT(PMIC_GLINK_CLIENT_ALTMODE)) {
		ret = pmic_glink_add_aux_device(pg, &pg->altmode_aux, "altmode");
		if (ret)
			goto out_release_ucsi_aux;
	}
	if (pg->data->client_mask & BIT(PMIC_GLINK_CLIENT_BATT)) {
		ret = pmic_glink_add_aux_device(pg, &pg->ps_aux, "power-supply");
		if (ret)
			goto out_release_altmode_aux;
	}

	if (pg->data->client_mask & BIT(PMIC_GLINK_CLIENT_RTC)) {
		ret = pmic_glink_add_aux_device(pg, &pg->rtc_aux, "rtc-glink");
		if (ret)
			goto out_release_ps_aux;
	}

	if (pg->data->charger_pdr_service_name && pg->data->charger_pdr_service_path) {
		service = pdr_add_lookup(pg->pdr, pg->data->charger_pdr_service_name,
					 pg->data->charger_pdr_service_path);
		if (IS_ERR(service)) {
			ret = dev_err_probe(&pdev->dev, PTR_ERR(service),
					    "failed adding pdr lookup for charger_pd\n");
			goto out_release_aux_devices;
		}
	}

	mutex_lock(&__pmic_glink_lock);
	__pmic_glink = pg;
	mutex_unlock(&__pmic_glink_lock);

	return 0;

out_release_aux_devices:
	if (pg->data->client_mask & BIT(PMIC_GLINK_CLIENT_RTC))
		pmic_glink_del_aux_device(pg, &pg->rtc_aux);
out_release_ps_aux:
	if (pg->data->client_mask & BIT(PMIC_GLINK_CLIENT_BATT))
		pmic_glink_del_aux_device(pg, &pg->ps_aux);
out_release_altmode_aux:
	if (pg->data->client_mask & BIT(PMIC_GLINK_CLIENT_ALTMODE))
		pmic_glink_del_aux_device(pg, &pg->altmode_aux);
out_release_ucsi_aux:
	if (pg->data->client_mask & BIT(PMIC_GLINK_CLIENT_UCSI))
		pmic_glink_del_aux_device(pg, &pg->ucsi_aux);
out_release_pdr_handle:
	pdr_handle_release(pg->pdr);

	return ret;
}

static void pmic_glink_remove(struct platform_device *pdev)
{
	struct pmic_glink *pg = dev_get_drvdata(&pdev->dev);

	pdr_handle_release(pg->pdr);

	if (pg->data->client_mask & BIT(PMIC_GLINK_CLIENT_BATT))
		pmic_glink_del_aux_device(pg, &pg->ps_aux);
	if (pg->data->client_mask & BIT(PMIC_GLINK_CLIENT_ALTMODE))
		pmic_glink_del_aux_device(pg, &pg->altmode_aux);
	if (pg->data->client_mask & BIT(PMIC_GLINK_CLIENT_UCSI))
		pmic_glink_del_aux_device(pg, &pg->ucsi_aux);
	if (pg->data->client_mask & BIT(PMIC_GLINK_CLIENT_RTC))
		pmic_glink_del_aux_device(pg, &pg->rtc_aux);

	guard(mutex)(&__pmic_glink_lock);
	__pmic_glink = NULL;
}

static const struct pmic_glink_data pmic_glink_glymur_data = {
	.client_mask = BIT(PMIC_GLINK_CLIENT_BATT) |
		       BIT(PMIC_GLINK_CLIENT_ALTMODE) |
		       BIT(PMIC_GLINK_CLIENT_UCSI) |
		       BIT(PMIC_GLINK_CLIENT_RTC),
};

static const struct pmic_glink_data pmic_glink_adsp_data = {
	.client_mask = BIT(PMIC_GLINK_CLIENT_BATT) |
		       BIT(PMIC_GLINK_CLIENT_ALTMODE) |
		       BIT(PMIC_GLINK_CLIENT_UCSI),
	.charger_pdr_service_name = "tms/servreg",
	.charger_pdr_service_path = "msm/adsp/charger_pd",
};

static const struct pmic_glink_data pmic_glink_soccp_data = {
	.client_mask = BIT(PMIC_GLINK_CLIENT_BATT) |
		       BIT(PMIC_GLINK_CLIENT_ALTMODE) |
		       BIT(PMIC_GLINK_CLIENT_UCSI),
};

static const struct of_device_id pmic_glink_of_match[] = {
	{ .compatible = "qcom,glymur-pmic-glink", .data = &pmic_glink_glymur_data },
	{ .compatible = "qcom,kaanapali-pmic-glink", .data = &pmic_glink_soccp_data },
	{ .compatible = "qcom,pmic-glink", .data = &pmic_glink_adsp_data },
	{}
};
MODULE_DEVICE_TABLE(of, pmic_glink_of_match);

static struct platform_driver pmic_glink_driver = {
	.probe = pmic_glink_probe,
	.remove = pmic_glink_remove,
	.driver = {
		.name = "qcom_pmic_glink",
		.of_match_table = pmic_glink_of_match,
	},
};

static int pmic_glink_init(void)
{
	int ret;

	ret = platform_driver_register(&pmic_glink_driver);
	if (ret < 0)
		return ret;

	ret = register_rpmsg_driver(&pmic_glink_rpmsg_driver);
	if (ret < 0) {
		platform_driver_unregister(&pmic_glink_driver);
		return ret;
	}

	return 0;
}
module_init(pmic_glink_init);

static void pmic_glink_exit(void)
{
	unregister_rpmsg_driver(&pmic_glink_rpmsg_driver);
	platform_driver_unregister(&pmic_glink_driver);
}
module_exit(pmic_glink_exit);

MODULE_DESCRIPTION("Qualcomm PMIC GLINK driver");
MODULE_LICENSE("GPL");
